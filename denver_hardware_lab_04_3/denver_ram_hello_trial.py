#!/usr/bin/env python3
"""EXPERIMENTAL Denver KMP-284RO **RAM-ONLY** USB homebrew test.

NOT A FIRMWARE UPDATE. DOES NOT SEND FLASH COMMANDS.
NOT HARDWARE TESTED. CAN CRASH CAMERA; power-cycle to recover if RAM-only.

Run a read-only inspection first:
  python3 denver_usb_ram_readonly_probe.py --firmware ORIGINAL.bin

After it passes, test a minimal OpenRISC return instruction before trying the
Hello Denver graphics payload:
  python3 denver_ram_hello_trial.py --firmware ORIGINAL.bin --trial smoke --acknowledge-ram-risk
  python3 denver_ram_hello_trial.py --firmware ORIGINAL.bin --trial hello --acknowledge-ram-risk

This tool refuses mismatched stock firmware, runtime helper bytes, nonzero RAM
scratch space, or mismatched payload. It uses SCSI vendor 0xCD to write into
RAM and reads back before invoking the optional callback. The branch ABI,
USB visibility of framebuffer, and device-specific graphics behavior are not
proven by this script, so successful USB transfers are not a proof of a screen.

IMPORTANT: With no SPI recovery, never put an experimental DestBin.bin on the
SD card. This USB test intentionally never uses an SD card update path.
"""
from __future__ import annotations
import argparse
import hashlib
import json
import struct
import sys
from datetime import datetime, timezone
from pathlib import Path

from denver_usb_ram_readonly_probe import (
    STOCK_HASH, STOCK_BYTES, FUNCTIONS, RAM_BASE, FLASH_BIAS,
    ReadOnlyCam, choose_device, memory_read_cdb, build_cbw, check_csw,
)

SCRATCH_ADDR = 0x0207DE88   # corresponding to verified stock-zero flash 0x7FE88
SCRATCH_OFFSET = 0x7FE88
PAYLOAD_SIZE = 792
PAYLOAD_HASH = 'ff1f8cc06fdb5c4e61ba78dc50d0e81fa7f2478647fe6a2d71e671345e1e6443'
# A tiny verifiable native smoke test. On execution it writes ASCII HELO to
# SCRATCH_ADDR+0x40 (inside an already verified all-zero RAM region) and returns.
# No firmware function calls or MMIO instructions.
SMOKE_MARKER_ADDR = SCRATCH_ADDR + 0x40
SMOKE_MARKER = b'HELO'
SMOKE_WORDS = (
    (6<<26)|(3<<21)|(SMOKE_MARKER_ADDR>>16),
    (0x2a<<26)|(3<<21)|(3<<16)|(SMOKE_MARKER_ADDR&0xffff),
    (6<<26)|(4<<21)|0x4f4c,
    (0x2a<<26)|(4<<21)|(4<<16)|0x4548,
    (0x35<<26)|(3<<16)|(4<<11),
    0x44004800,  # l.jr r9
    0x15000000,  # l.nop; harmless for both ND and delay-slot cores
)
SMOKE = struct.pack('<7I', *SMOKE_WORDS)
SMOKE_SUCCESS_FILE = Path(__file__).with_name('denver_ram_smoke_pass.json')
WRITE_HELPER = 0x02052BD8
READ_HELPER = 0x02052B60
MAX_CHUNK = 512


def out_cdb(dest: int) -> bytes:
    # Explicitly restrict all memory modifications to one known stock-zero RAM area.
    if not SCRATCH_ADDR <= dest < SCRATCH_ADDR + PAYLOAD_SIZE:
        raise ValueError('USB RAM write target is outside the one allowed scratch region')
    return b'\xcd' + struct.pack('<III', WRITE_HELPER, dest, 0xffffffff) + b'\xff\xff\xff'


def invoke_cdb(addr: int, callback: int) -> bytes:
    # invoke routine using an IN-only request, as documented in earlier AX3295B
    # reverse engineering; never invoke arbitrary firmware or flash functions.
    if (addr, callback) != (SCRATCH_ADDR, SCRATCH_ADDR):
        raise ValueError('Only the pre-verified scratch entry may be invoked')
    return b'\xcd' + struct.pack('<III', READ_HELPER, addr, callback) + b'\xff\xff\xff'


class TrialCam(ReadOnlyCam):
    def write_ram(self, dest: int, data: bytes) -> None:
        if not (1 <= len(data) <= MAX_CHUNK and dest + len(data) <= SCRATCH_ADDR + PAYLOAD_SIZE):
            raise ValueError('RAM write exceeded the allowlisted zero patch region')
        self.tag += 1
        cdb = out_cdb(dest)
        cbw = struct.pack('<IIIBBB', 0x43425355, self.tag, len(data), 0x00, 0, 16) + cdb
        if self.dev.write(self.ep_out, cbw, timeout=5000) != len(cbw):
            raise RuntimeError('Short USB CBW write; no callback invoked')
        if self.dev.write(self.ep_out, data, timeout=5000) != len(data):
            raise RuntimeError('Short USB data-OUT write; no callback invoked')
        status = bytes(self.dev.read(self.ep_in, 13, timeout=5000))
        check_csw(status, self.tag, len(data))

    def invoke(self, timeout_ms=10000):
        self.tag += 1
        cdb = invoke_cdb(SCRATCH_ADDR, SCRATCH_ADDR)
        cbw = build_cbw(cdb, 16, self.tag)
        if self.dev.write(self.ep_out, cbw, timeout=5000) != len(cbw):
            raise RuntimeError('Short invoke command write')
        reply = bytes(self.dev.read(self.ep_in, 16, timeout=timeout_ms))
        if len(reply) != 16:
            raise RuntimeError(f'Callback did not return expected 16-byte read ({len(reply)} bytes)')
        status = bytes(self.dev.read(self.ep_in, 13, timeout=5000))
        check_csw(status, self.tag, 16)
        return reply


def read_mem(cam, address: int, size: int) -> bytes:
    out=bytearray()
    while len(out)<size:
        n=min(MAX_CHUNK,size-len(out))
        out.extend(cam.read(memory_read_cdb(address+len(out)), n))
    return bytes(out)


def verify_runtime(cam, stock: bytes, *, scratch_address=SCRATCH_ADDR, scratch_size=PAYLOAD_SIZE) -> None:
    iq=cam.read(bytes.fromhex('120000002400'),36)
    if (iq[8:16].strip(),iq[16:32].strip(),iq[32:36].strip()) != (b'Buildwin',b'Media-Player',b'1.00'):
        raise RuntimeError('Unexpected inquiry response; refusing write')
    for name,(addr,size) in FUNCTIONS.items():
        observed=read_mem(cam,addr,size)
        pos=addr-RAM_BASE+FLASH_BIAS
        if observed!=stock[pos:pos+size]:
            raise RuntimeError(f'Live code fingerprint failed at {name}, {addr:#x}; refusing write')
    original=read_mem(cam,scratch_address,scratch_size)
    if original!=b'\x00'*scratch_size:
        raise RuntimeError(f'RAM scratch {scratch_address:#x} not zero or does not match stock; refusing write')


def run_trial(args):
    import usb.core,usb.util
    stock=args.firmware.read_bytes()
    if len(stock)!=STOCK_BYTES or hashlib.sha256(stock).hexdigest()!=STOCK_HASH:
        raise RuntimeError('Invalid original firmware supplied; refusing write')
    if stock[SCRATCH_OFFSET:SCRATCH_OFFSET+PAYLOAD_SIZE]!=b'\x00'*PAYLOAD_SIZE:
        raise RuntimeError('Original firmware scratch region is not zero; refusing write')
    if args.trial=='hello':
        payload=args.payload.read_bytes()
        if len(payload)!=PAYLOAD_SIZE or hashlib.sha256(payload).hexdigest()!=PAYLOAD_HASH:
            raise RuntimeError('Hello payload does not match verified research artifact; refusing write')
    else:payload=SMOKE
    if args.trial=='hello':
        if not SMOKE_SUCCESS_FILE.is_file():
            raise RuntimeError('Run and pass the RAM-only smoke test on this Mac before requesting Hello Denver')
        proof=json.loads(SMOKE_SUCCESS_FILE.read_text())
        if proof.get('verified') != 'native marker written by code callback' or proof.get('stock_sha256') != STOCK_HASH:
            raise RuntimeError('The RAM execution smoke-test proof is invalid')
    dev=choose_device(args.vid,args.pid)
    cfg=dev.get_active_configuration()
    cs=[]
    for intf in cfg:
        if (intf.bInterfaceClass,intf.bInterfaceSubClass,intf.bInterfaceProtocol)!=(8,6,80):continue
        epsin=[e.bEndpointAddress for e in intf if (e.bEndpointAddress&0x80) and (e.bmAttributes&3)==2]
        epsout=[e.bEndpointAddress for e in intf if not(e.bEndpointAddress&0x80) and (e.bmAttributes&3)==2]
        if len(epsin)==1 and len(epsout)==1:cs.append((intf.bInterfaceNumber,epsin[0],epsout[0]))
    if cs!=[(4,0x81,0x01)]:
        raise RuntimeError(f'Unexpected USB endpoint profile {cs}; no RAM write attempted')
    # Capture must already be possible; do not detach/eject any mounted disk automatically.
    cam=TrialCam(dev,4,0x81,0x01,detach=args.detach)
    written=False
    invoked=False
    try:
        verify_runtime(cam,stock)
        print('Verified live Denver USB helpers and zero RAM scratch.',flush=True)
        # Split multi-packet writes so that the receiver's 512-byte chunks
        # and the host's bulk write boundaries agree.
        for off in range(0,len(payload),MAX_CHUNK):
            cam.write_ram(SCRATCH_ADDR+off,payload[off:off+MAX_CHUNK])
            written=True
        if read_mem(cam,SCRATCH_ADDR,len(payload))!=payload:
            raise RuntimeError('RAM readback mismatch: will not invoke code')
        print(f'RAM payload ({len(payload)} bytes) read back exactly.',flush=True)
        # Cache coherency: independent AX3295B researcher found that reading
        # >= 8 KiB after upload evicts data-cache lines before code execution.
        # This method is a best-effort heuristic on the Denver, not proof.
        for off in range(0,16384,MAX_CHUNK):
            cam.read(memory_read_cdb(0x02001000+off),MAX_CHUNK)
        print('Read 16 KiB of unchanged firmware memory (cache-eviction attempt).',flush=True)
        # The callback is never any address except our zero-padded scratch.
        invoked=True
        result=cam.invoke()
        print(f'{args.trial.upper()} callback returned through USB: {result.hex()}',flush=True)
        if args.trial=='smoke':
            marker=read_mem(cam,SMOKE_MARKER_ADDR,len(SMOKE_MARKER))
            if marker!=SMOKE_MARKER:
                raise RuntimeError(f'Callback did not produce the expected RAM marker ({marker.hex()}); refusing Hello trial')
            SMOKE_SUCCESS_FILE.write_text(json.dumps({
                'datetime_utc':datetime.now(timezone.utc).isoformat(),
                'stock_sha256':STOCK_HASH,
                'verified':'native marker written by code callback',
                'marker_address':hex(SMOKE_MARKER_ADDR),
                'device_vid_pid':f'{dev.idVendor:04x}:{dev.idProduct:04x}',
            },indent=2)+'\n')
            print('PASS: actual native RAM execution established by HELO marker!',flush=True)
        else:
            print('HELLO trial returned; please inspect the camera screen. Display result is not verified by USB.',flush=True)
        return 0
    finally:
        # Restore only when the USB session remains alive; if the camera
        # reset/disconnected, no flash changes were requested by this tool.
        if written:
            try:
                for off in range(0,PAYLOAD_SIZE,MAX_CHUNK):
                    cam.write_ram(SCRATCH_ADDR+off,b'\x00'*min(MAX_CHUNK,PAYLOAD_SIZE-off))
                if read_mem(cam,SCRATCH_ADDR,PAYLOAD_SIZE)!=b'\x00'*PAYLOAD_SIZE:
                    print('WARNING: RAM restoration could not be verified.',file=sys.stderr)
                else:
                    print('Original RAM scratch restored to zeros.',flush=True)
            except Exception as e:
                print(f'WARNING: RAM restoration unavailable ({e}). Power-cycle the camera.',file=sys.stderr)
        cam.close()


def main():
    ap=argparse.ArgumentParser(description=__doc__,formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--firmware',type=Path,required=True,help='Exact stock 8 MiB flash backup')
    ap.add_argument('--trial',choices=['smoke','hello'],required=True)
    ap.add_argument('--payload',type=Path,default=Path(__file__).with_name('denver_hello_ram_payload_UNTESTED.bin'))
    ap.add_argument('--vid',type=lambda x:int(x,0))
    ap.add_argument('--pid',type=lambda x:int(x,0))
    ap.add_argument('--detach',action='store_true',help='Verify/unmount the identified Buildwin USB disk and claim the interface (macOS sudo)')
    ap.add_argument('--acknowledge-ram-risk',action='store_true',help='Required: confirms that RAM-only USB tests can hang/crash this camera')
    args=ap.parse_args()
    if not args.acknowledge_ram_risk:
        ap.error('Specify --acknowledge-ram-risk after reviewing safety notes; no command sent')
    try:
        return run_trial(args)
    except Exception as e:
        print(f'UNVERIFIED TRIAL FAILED / HOLD: {e}',file=sys.stderr)
        return 1

if __name__=='__main__':
    sys.exit(main())

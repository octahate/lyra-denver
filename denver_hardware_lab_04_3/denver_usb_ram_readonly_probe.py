#!/usr/bin/env python3
"""Denver KMP-284RO: READ-ONLY USB memory interface verification.

This tool does NOT send USB data-out payloads, write to RAM, execute code,
invoke firmware flash routines, or alter DestBin.bin. It verifies the exact
runtime code for the observed Denver USB read/write helpers before any later
RAM-only test can be considered.

Requires pyusb (`python3 -m pip install pyusb`) and libusb, on the Mac which
has physical access to the device. Under macOS the storage-driver interface
may need to be unmounted/captured using the existing known-working reader.

Usage:
  python3 denver_usb_ram_readonly_probe.py --firmware /path/to/stock.bin
  python3 denver_usb_ram_readonly_probe.py --firmware /path/to/stock.bin --vid 0x0219 --pid 0x3280

Notes: Vendor debug reads are themselves experimentally documented, not an
ordinary SCSI feature. The default candidate VID/PID pairs are only based on
other Buildwin AX32xx devices, not guaranteed IDs of this Denver unit.
"""
from __future__ import annotations

import argparse
import os
import plistlib
import subprocess
import platform
import hashlib
import json
import struct
import sys
from datetime import datetime, timezone
from pathlib import Path

STOCK_HASH = 'd61167603defa3fd8fc61ddb0d73da723b142391d64a4b216ab06c9cf6136acb'
STOCK_BYTES = 8_388_608
RAM_BASE = 0x02000000
FLASH_BIAS = 0x2000
# All these locations lie within the previously byte-matched portion of ROM->RAM mapping.
FUNCTIONS = {
    'usb_send_memory': (0x02052B60, 128),
    'usb_receive_memory': (0x02052BD8, 128),
    'usb_vendor_cdb_decode': (0x02053564, 128),
}
CANDIDATE_PAIRS = ((0x0219, 0x3280), (0x1908, 0x3283))


def build_cbw(cdb: bytes, length: int, tag: int) -> bytes:
    if not 1 <= len(cdb) <= 16 or not 1 <= length <= 512:
        raise ValueError('USB CDB/length outside strict read-only bounds')
    return struct.pack('<IIIBBB', 0x43425355, tag, length, 0x80, 0, len(cdb)) + cdb.ljust(16, b'\x00')


def memory_read_cdb(address: int) -> bytes:
    # SDK entry 0x118 was used to read memory on the already backed-up device.
    # This is an IN transfer only. No callback/execute address is set.
    if not (RAM_BASE <= address < 0x02100000):
        raise ValueError('RAM source outside bounded firmware-code region')
    return b'\xcd' + struct.pack('<III', 0x118, address, 0xffffffff) + b'\xff\xff\xff'


def check_csw(data: bytes, tag: int, expected_bytes: int) -> None:
    if len(data) != 13:
        raise RuntimeError(f'Unexpected CSW length {len(data)}')
    signature, reply_tag, residue, status = struct.unpack('<IIIB', data)
    if signature != 0x53425355 or reply_tag != tag or residue != 0 or status != 0:
        raise RuntimeError(f'Failed CSW: signature={signature:#x} tag={reply_tag} residue={residue} status={status}')


def mac_camera_disk():
    """Identify the single Buildwin USB-backed disk; never guess a disk number."""
    if platform.system() != 'Darwin':
        raise RuntimeError('--detach is supported only on macOS')
    try:
        tree = plistlib.loads(subprocess.check_output(
            ['/usr/sbin/ioreg', '-r', '-c', 'IOSCSIPeripheralDeviceNub', '-l', '-a']))
    except Exception as e:
        raise RuntimeError(f'Cannot inspect macOS disk identity: {e}') from e
    matches=[]
    def walk(node, target=False):
        if isinstance(node,list):
            for item in node:walk(item,target)
        elif isinstance(node,dict):
            target = target or (node.get('Vendor Identification')=='Buildwin' and
                         node.get('Product Identification')=='Media-Player' and
                         node.get('Product Revision Level')=='1.00')
            if target and node.get('Whole') and node.get('BSD Name'):
                matches.append(node['BSD Name'])
            walk(node.get('IORegistryEntryChildren',[]),target)
    walk(tree)
    matches=list(set(matches))
    if len(matches)!=1:
        raise RuntimeError(f'Expected one identifiable Buildwin USB disk; found {matches}')
    disk=matches[0]
    info=plistlib.loads(subprocess.check_output(
        ['/usr/sbin/diskutil','info','-plist',disk]))
    if info.get('Internal') is not False or info.get('BusProtocol')!='USB' or not info.get('WholeDisk'):
        raise RuntimeError('The candidate disk is not a verified external USB whole disk')
    if info.get('Size',0) < 1024*1024:
        raise RuntimeError('Suspiciously small USB medium, refusing disk detach')
    return disk


class ReadOnlyCam:
    def __init__(self, device, interface, ep_in, ep_out, detach=False):
        self.dev, self.interface, self.ep_in, self.ep_out = device, interface, ep_in, ep_out
        self.tag = 0
        self.detached = False
        self.claimed = False
        import usb.util
        self.usb_util = usb.util
        try:
            if device.is_kernel_driver_active(interface):
                if not detach:
                    raise RuntimeError('Storage driver owns the USB interface. Use --detach as root to safely unmount and capture the specific Buildwin disk; no command sent.')
                if os.geteuid()!=0:
                    raise RuntimeError('Run with sudo for --detach; no command sent')
                disk=mac_camera_disk()
                subprocess.run(['/usr/sbin/diskutil','unmountDisk',disk],check=True)
                device.detach_kernel_driver(interface)
                self.detached=True
        except (NotImplementedError, usb.core.USBError) as e:
            # Some backends cannot determine whether a kernel driver is bound.
            raise RuntimeError(f'Cannot verify USB interface ownership safely: {e}') from e
        usb.util.claim_interface(device, interface)
        self.claimed = True

    def close(self):
        if self.claimed:
            self.usb_util.release_interface(self.dev, self.interface)
            self.claimed = False
        if self.detached:
            try:
                self.dev.attach_kernel_driver(self.interface)
            except Exception:
                print('WARNING: macOS driver did not reattach. Disconnect and reconnect the USB cable.',file=sys.stderr)
        self.usb_util.dispose_resources(self.dev)

    def read(self, cdb: bytes, length: int) -> bytes:
        if cdb != bytes.fromhex('120000002400') and not (len(cdb) == 16 and cdb[0] == 0xcd and
                    struct.unpack_from('<I', cdb, 1)[0] == 0x118 and
                    struct.unpack_from('<I', cdb, 9)[0] == 0xffffffff and
                    cdb[13:16] == b'\xff\xff\xff'):
            raise RuntimeError('Disallowed command: only INQUIRY and verified SDK read helper supported')
        self.tag += 1
        packet = build_cbw(cdb, length, self.tag)
        if self.dev.write(self.ep_out, packet, timeout=5000) != len(packet):
            raise RuntimeError('Short CBW write')
        payload = bytes(self.dev.read(self.ep_in, length, timeout=5000))
        if payload[:4] == b'USBS':
            raise RuntimeError('Camera returned status without requested payload')
        if len(payload) != length:
            raise RuntimeError(f'Short read: {len(payload)} != {length}')
        csw = bytes(self.dev.read(self.ep_in, 13, timeout=5000))
        check_csw(csw, self.tag, length)
        return payload


def choose_device(vid, pid):
    import usb.core
    if (vid is None) != (pid is None):
        raise ValueError('Supply both --vid and --pid, or neither')
    pairs = [(vid, pid)] if vid is not None else list(CANDIDATE_PAIRS)
    matching = []
    for x, y in pairs:
        matching.extend(list(usb.core.find(find_all=True, idVendor=x, idProduct=y) or []))
    if len(matching) != 1:
        raise RuntimeError('Expected exactly one candidate Buildwin USB camera; found '
                           f'{len(matching)}. Use --vid and --pid from your previously working dump tool.')
    return matching[0]


def run(args):
    try:
        import usb.core
        import usb.util
    except ImportError as e:
        raise RuntimeError('Install PyUSB: python3 -m pip install pyusb') from e
    fw = args.firmware.read_bytes()
    if len(fw) != STOCK_BYTES or hashlib.sha256(fw).hexdigest() != STOCK_HASH:
        raise RuntimeError('Stock firmware file differs from the verified 8 MiB dump; aborting')
    dev = choose_device(args.vid, args.pid)
    cfg = dev.get_active_configuration()
    candidates=[]
    for interface in cfg:
        if (interface.bInterfaceClass, interface.bInterfaceSubClass, interface.bInterfaceProtocol) != (8, 6, 80):
            continue
        ineps = [e.bEndpointAddress for e in interface if usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN and e.bmAttributes & 3 == 2]
        outeps = [e.bEndpointAddress for e in interface if usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_OUT and e.bmAttributes & 3 == 2]
        if len(ineps) == 1 and len(outeps) == 1:
            candidates.append((interface.bInterfaceNumber, ineps[0], outeps[0]))
    if len(candidates) != 1:
        raise RuntimeError(f'Expected exactly one MSC bulk interface; found {len(candidates)}. No USB command sent.')
    inf, ep_in, ep_out = candidates[0]
    if (inf, ep_in, ep_out) != (4, 0x81, 0x01):
        raise RuntimeError('Different USB endpoint layout from the researched AX32xx profile; no USB command sent.')
    cam = ReadOnlyCam(dev, inf, ep_in, ep_out, detach=args.detach)
    try:
        inq = cam.read(bytes.fromhex('120000002400'), 36)
        vendor, product, revision = (inq[8:16].strip(), inq[16:32].strip(), inq[32:36].strip())
        if (vendor, product, revision) != (b'Buildwin', b'Media-Player', b'1.00'):
            raise RuntimeError(f'SCSI inquiry does not match known profile: {vendor!r} / {product!r} / {revision!r}')
        hashes = {}
        for name, (address, size) in FUNCTIONS.items():
            observed = cam.read(memory_read_cdb(address), size)
            flash_off = address - RAM_BASE + FLASH_BIAS
            expected = fw[flash_off:flash_off+size]
            if observed != expected:
                raise RuntimeError(f'FAIL {name} at {address:#010x}: live RAM differs from stock code. No RAM writes attempted.')
            hashes[name] = {'runtime_address': f'0x{address:08X}', 'size': size,
                            'sha256': hashlib.sha256(observed).hexdigest()}
            print(f'PASS {name}: {address:#010x} exactly matches stock', flush=True)
        report = {'datetime_utc': datetime.now(timezone.utc).isoformat(),
                  'usb_vid_pid': f'{dev.idVendor:04x}:{dev.idProduct:04x}',
                  'stock_sha256': STOCK_HASH, 'live_function_fingerprints': hashes,
                  'usb_data_out_payloads_sent': False, 'ram_write_attempted': False,
                  'code_execution_attempted': False, 'flash_write_attempted': False,
                  'result': 'READ-ONLY LIVE USB CHECK PASSED; RAM UPLOAD STILL UNTESTED'}
        args.output.write_text(json.dumps(report, indent=2) + '\n')
        print(f'SAVED {args.output}\nNo RAM or flash writes were performed.', flush=True)
    finally:
        cam.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--firmware', required=True, type=Path, help='Exact original 8 MiB Denver flash backup')
    ap.add_argument('--vid', type=lambda v: int(v, 0), help='Camera USB vendor ID (if different from defaults)')
    ap.add_argument('--pid', type=lambda v: int(v, 0), help='Camera USB product ID (if different from defaults)')
    ap.add_argument('--output', type=Path, default=Path('denver_live_usb_fingerprint.json'))
    ap.add_argument('--detach', action='store_true', help='On macOS, verify and unmount only one Buildwin USB disk, then capture its interface (requires sudo)')
    args = ap.parse_args()
    try:
        run(args)
    except Exception as e:
        print('HOLD:', str(e), file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())

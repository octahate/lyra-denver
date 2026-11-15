"""Read one existing file on the Denver's own SD card into RAM over USB."""
from __future__ import annotations

import argparse
from contextlib import redirect_stderr
from datetime import datetime, timezone
import hashlib
import io
import struct
import subprocess
import sys
import time

from run import ROOT, Journal, checked_write
from denver_graphics_test import OR1K
from denver_ram_hello_trial import MAX_CHUNK, PAYLOAD_SIZE, SCRATCH_ADDR, TrialCam, read_mem, verify_runtime
from denver_usb_ram_readonly_probe import choose_device, mac_camera_disk
from hardware_lab import clear, stock_verified
from system_usb_probe import SYMBOLS, load32, require_profile, sfgtui, validate_sd_filename, verify_live_apis

BLOCK = MAX_CHUNK
BUFFER, CONTROL, RESULT = 256, 768, 784
OPEN, READ, CLOSE, SIZE = range(4)
MARKER = b'SDS1'
CALLS = ('sd_open', 'sd_read', 'sd_close')
DEFAULT_FILE = 'PHOTO/PHO00000.JPG'


def build_payload(with_size=False):
    a = OR1K(SCRATCH_ADDR)
    a.addi(1, 1, -8)
    a.sw(9, 1)
    a.sw(14, 1, 4)
    load32(a, 14, SCRATCH_ADDR)
    a.lwz(6, 14, CONTROL)
    a.sfeqi(6, OPEN)
    a.bf('open')

    a.lwz(3, 14, CONTROL + 4)
    a.addi(11, 0, -1)
    sfgtui(a, 3, 3)
    a.bf('done')
    a.sfeqi(6, CLOSE)
    a.bf('close')
    if with_size:
        a.sfeqi(6, SIZE)
        a.bf('size')
    a.sfnei(6, READ)
    a.bf('done')
    a.addi(4, 14, BUFFER)
    a.addi(5, 0, BLOCK)
    a.jal(SYMBOLS['sd_read'])
    a.j('done')

    a.label('open')
    a.addi(3, 14, BUFFER)
    a.addi(4, 0, 1)
    a.jal(SYMBOLS['sd_open'])
    a.j('done')

    a.label('close')
    a.jal(SYMBOLS['sd_close'])
    if with_size:
        a.j('done')
        a.label('size')
        a.jal(SYMBOLS['sd_size'])

    a.label('done')
    a.sw(11, 14, RESULT + 4)
    load32(a, 3, int.from_bytes(MARKER, 'little'))
    a.sw(3, 14, RESULT)
    a.lwz(9, 1)
    a.lwz(14, 1, 4)
    a.addi(1, 1, 8)
    a.jr(9)
    code = bytes(a.assemble())
    if len(code) > BUFFER or BUFFER + BLOCK != CONTROL or RESULT + 8 != PAYLOAD_SIZE:
        raise RuntimeError('Invalid SD scratch layout')
    return code.ljust(PAYLOAD_SIZE, b'\x00')


class Stream:
    def __init__(self, cam, journal):
        self.cam = cam
        self.journal = journal
        self.pending = False
        self.slot = None

    def invoke(self, command, data=None):
        if data is not None:
            self.cam.write_ram(SCRATCH_ADDR + BUFFER, data)
        slot = self.slot if self.slot is not None else 0
        checked_write(self.cam, CONTROL, struct.pack('<II16x', command, slot), self.journal)
        self.pending = True
        self.cam.invoke()
        self.pending = False
        marker, result = struct.unpack('<4si', read_mem(self.cam, SCRATCH_ADDR + RESULT, 8))
        if marker != MARKER:
            raise RuntimeError('Denver SD callback did not return its fresh marker')
        return result

    def close(self):
        if self.slot is None:
            return
        result = self.invoke(CLOSE)
        self.journal.record('native_sd_close', slot=self.slot, result=result)
        if result != 0:
            raise RuntimeError(f'Denver SD close returned {result}')
        self.slot = None

    def open(self, filename):
        slot = self.invoke(OPEN, filename)
        self.journal.record('native_sd_open', mode='read-only', result=slot,
                            filename=filename.rstrip(b'\x00').decode('ascii'))
        if not 0 <= slot <= 3:
            raise RuntimeError(f'Denver could not open the card file (stock return {slot})')
        self.slot = slot

    def read_pass(self, filename, limit, number):
        self.journal.begin(f'native-sd-open-pass-{number}')
        self.open(filename)
        sha256 = hashlib.sha256()
        count = chunks = 0
        self.journal.begin(f'native-sd-read-pass-{number}')
        started = time.monotonic()
        # Different fills expose an unchanged or partial native output buffer.
        padding = bytes([0xa5 if number == 1 else 0x5a]) * BLOCK
        while count < limit:
            result = self.invoke(READ, padding)
            if not 0 <= result <= BLOCK:
                raise RuntimeError(f'Denver SD read returned {result} after {count} bytes')
            if result == 0:
                break
            data = read_mem(self.cam, SCRATCH_ADDR + BUFFER, result)
            if chunks == 0:
                self.journal.record('native_sd_prefix', pass_number=number, first_16_hex=data[:16].hex())
            count += result
            chunks += 1
            sha256.update(data)
            self.journal.record('native_sd_chunk', pass_number=number, bytes=result, total_bytes=count)
            if result < BLOCK:
                break
        self.close()
        result = {'bytes': count, 'chunks': chunks, 'sha256': sha256.hexdigest()}
        self.journal.record('native_sd_pass', pass_number=number, duration_s=round(time.monotonic()-started, 3), **result)
        return result


def claim_sd_device(journal, camera=TrialCam):
    dev = choose_device(None, None)
    require_profile(dev)
    disk = mac_camera_disk()
    journal.begin('unmount-denver-disk')
    if not dev.is_kernel_driver_active(4):
        subprocess.run(['/usr/sbin/diskutil', 'unmountDisk', disk], check=True)
    # With a bound storage driver, TrialCam unmounts the verified Buildwin disk
    # before detaching the driver and claiming USB.
    cam = camera(dev, 4, 0x81, 0x01, detach=True)
    journal.record('macos_denver_disk_unmounted', disk=disk)
    return cam


def live(filename, limit, journal):
    cam = stream = None
    dirty = False
    status = 'error'
    restored = None
    try:
        journal.begin('verify-stock-and-device')
        stock = stock_verified()
        cam = claim_sd_device(journal)
        journal.begin('verify-live-firmware')
        verify_runtime(cam, stock)
        verify_live_apis(cam, stock, CALLS)
        journal.begin('upload-sd-ram-payload')
        dirty = True
        checked_write(cam, 0, build_payload(), journal)
        stream = Stream(cam, journal)
        first = stream.read_pass(filename, limit, 1)
        second = stream.read_pass(filename, limit, 2)
        same = first == second
        journal.record('native_sd_compare', matched=same, **first)
        if not same or first['bytes'] <= BLOCK:
            raise RuntimeError('Expected matching streams spanning more than one 512-byte read')
        print(f"Native SD read verified: {first['bytes']} bytes per pass across {first['chunks']} chunks.", flush=True)
        status = 'complete'
    except KeyboardInterrupt:
        status = 'interrupted'
    except Exception as exc:
        journal.record('error', stage=journal.stage, message=str(exc))
        print(f'Stopped during {journal.stage}: {exc}', file=sys.stderr, flush=True)
    finally:
        if stream is not None and stream.pending:
            status = 'error'
            restored = False
            journal.record('cleanup_skipped', reason='native callback return unconfirmed')
            print('Power-cycle the Denver before retrying. The last RAM callback did not return.', file=sys.stderr)
        elif cam is not None and dirty:
            try:
                if stream is not None:
                    stream.close()
                restored = clear(cam)
                if not restored:
                    raise RuntimeError('Scratch RAM did not read back as all zeroes')
            except Exception as exc:
                status = 'error'
                restored = False
                journal.record('cleanup_error', message=str(exc))
                print(f'Could not verify cleanup. Power-cycle the Denver. {exc}', file=sys.stderr)
        if cam is not None:
            notice = io.StringIO()
            try:
                with redirect_stderr(notice):
                    cam.close()
            except Exception as exc:
                status = 'error'
                journal.record('cleanup_error', stage='release-usb', message=str(exc))
            warning = notice.getvalue().strip()
            journal.record('usb_closed', warning=warning or None)
            if warning:
                print(warning, file=sys.stderr)
        journal.record('summary', status=status, scratch_restored=restored)
    return int(status == 'error')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--file', default=DEFAULT_FILE, help='Existing path relative to the Denver SD card root')
    parser.add_argument('--bytes', type=int, default=4096, help='Read limit per pass (1024–65536, multiple of 512)')
    parser.add_argument('--usb', action='store_true', help='Unmount the identified Denver disk and run the native read test')
    args = parser.parse_args()
    if not 1024 <= args.bytes <= 65536 or args.bytes % BLOCK:
        parser.error('--bytes must be a multiple of 512 between 1024 and 65536')
    try:
        name = validate_sd_filename(args.file)
    except ValueError as exc:
        parser.error(str(exc))
    results = ROOT / 'results'
    results.mkdir(exist_ok=True)
    stamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    report = results / f'{stamp}-sd-stream.jsonl'
    print(f'Run report: {report}', flush=True)
    with report.open('x', encoding='utf-8') as file:
        journal = Journal(file)
        journal.record('start', mode='usb' if args.usb else 'offline', sd_path=args.file,
                       bytes_per_pass=args.bytes, sd_writes=False, flash_writes=False)
        if args.usb:
            return live(name, args.bytes, journal)
        payload = build_payload()
        journal.record('summary', status='offline_complete', payload_bytes=len(payload), usb_access=False)
        print('Offline payload check passed. Add --usb to read from the Denver.')
        return 0


if __name__ == '__main__':
    sys.exit(main())

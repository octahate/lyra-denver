"""Index music on the Denver SD card using native, read-only directory-sector access."""
from __future__ import annotations

import argparse
from contextlib import redirect_stderr
from datetime import datetime, timezone
from functools import lru_cache
import io
import json
import struct
import sys

from run import ROOT, Journal, checked_write
from fat_index import FatVolume
from sd_import import AUDIO_SUFFIXES
from sd_stream import claim_sd_device
from denver_graphics_test import OR1K
from denver_ram_hello_trial import PAYLOAD_SIZE, SCRATCH_ADDR, read_mem, verify_runtime
from denver_usb_ram_readonly_probe import FLASH_BIAS, RAM_BASE
from hardware_lab import clear, evict, stock_verified
from system_usb_probe import load32

DISK_READ, SD_READ = 0x02070AE8, 0x02049550
READ_PTR, CAPACITY = 0x020A73BC, 0x0209EC24
# The stock SD backend requires alignment. This places the 512-byte buffer on a 64-byte boundary.
BUFFER, CONTROL, RESULT = 248, 768, 784
MARKER = b'SDI1'
SECTOR = 512


def build_payload():
    a = OR1K(SCRATCH_ADDR)
    a.addi(1, 1, -8)
    a.sw(9, 1)
    a.sw(14, 1, 4)
    load32(a, 14, SCRATCH_ADDR)
    a.addi(3, 0, 0)  # physical drive argument, ignored by the stock SD wrapper
    a.addi(4, 14, BUFFER)
    a.lwz(5, 14, CONTROL)
    a.addi(6, 0, 1)  # one sector only
    a.jal(DISK_READ)
    a.sw(11, 14, RESULT + 4)
    load32(a, 3, int.from_bytes(MARKER, 'little'))
    a.sw(3, 14, RESULT)
    a.lwz(9, 1)
    a.lwz(14, 1, 4)
    a.addi(1, 1, 8)
    a.jr(9)
    code = bytes(a.assemble())
    if len(code) > BUFFER or BUFFER + SECTOR > CONTROL or (SCRATCH_ADDR + BUFFER) % 64:
        raise RuntimeError('Invalid directory-sector RAM layout')
    return code.ljust(PAYLOAD_SIZE, b'\x00')


class SectorReader:
    def __init__(self, cam, journal, capacity, limit):
        self.cam, self.journal = cam, journal
        self.capacity, self.limit = capacity, limit
        self.sectors = 0
        self.pending = False
        self.read = lru_cache(maxsize=256)(self.read)

    def read(self, sector):
        if not 0 <= sector < self.capacity:
            raise ValueError(f'Card sector {sector} is outside reported capacity')
        if self.sectors >= self.limit:
            raise RuntimeError('Reached the directory-sector limit. Increase --max-sectors and retry.')
        self.journal.stage = f'native-read-sector-{sector}'
        # Clear the result and read back the bounded argument before execution.
        command = struct.pack('<I20x', sector)
        self.cam.write_ram(SCRATCH_ADDR + CONTROL, command)
        if read_mem(self.cam, SCRATCH_ADDR + CONTROL, len(command)) != command:
            raise RuntimeError('Directory sector argument failed RAM readback')
        evict(self.cam)
        self.pending = True
        self.cam.invoke()
        self.pending = False
        marker, result = struct.unpack('<4si', read_mem(self.cam, SCRATCH_ADDR + RESULT, 8))
        if marker != MARKER or result != 0:
            raise RuntimeError(f'Stock SD sector read failed for sector {sector} (result {result})')
        data = read_mem(self.cam, SCRATCH_ADDR + BUFFER, SECTOR)
        self.sectors += 1
        if self.sectors % 128 == 0:
            print(f'Checked {self.sectors:,} directory and FAT sectors…', flush=True)
            self.journal.record('index_progress', sectors=self.sectors)
        return data


def live(journal, limit):
    cam = reader = None
    dirty = False
    try:
        journal.begin('verify-stock-and-device')
        stock = stock_verified()
        cam = claim_sd_device(journal)
        journal.begin('verify-native-sd-sector-functions')
        verify_runtime(cam, stock)
        for address in (DISK_READ, SD_READ):
            offset = address - RAM_BASE + FLASH_BIAS
            if read_mem(cam, address, 32) != stock[offset:offset + 32]:
                raise RuntimeError(f'Live stock SD code differs at {address:#x}')
        target = struct.unpack('<I', read_mem(cam, READ_PTR, 4))[0]
        capacity = struct.unpack('<I', read_mem(cam, CAPACITY, 4))[0]
        if target != SD_READ or capacity < 2048:
            raise RuntimeError(f'Stock SD backend is not ready (callback {target:#x}, sectors {capacity})')
        journal.record('native_sd_geometry', sector_bytes=SECTOR, card_sectors=capacity,
                       fatfs_read=hex(DISK_READ), sd_backend=hex(target))
        journal.begin('upload-index-ram-payload')
        dirty = True
        checked_write(cam, 0, build_payload(), journal)
        reader = SectorReader(cam, journal, capacity, limit)
        volume = FatVolume.detect(reader.read, capacity)
        journal.record('fat_volume', filesystem=volume.kind, partition_start=volume.start)
        catalog = volume.catalog(AUDIO_SUFFIXES)
        catalog['sectors_read'] = reader.sectors
        return catalog
    finally:
        if cam is not None:
            try:
                if reader is not None and reader.pending:
                    journal.record('cleanup_skipped', reason='native callback return unconfirmed')
                    print('Power-cycle the Denver before retrying.', file=sys.stderr)
                elif dirty:
                    restored = clear(cam)
                    journal.record('scratch_restore', verified=restored)
                    if not restored:
                        raise RuntimeError('Scratch RAM did not read back as zero. Power-cycle the Denver.')
            finally:
                warning = io.StringIO()
                with redirect_stderr(warning):
                    cam.close()
                message = warning.getvalue().strip()
                journal.record('usb_closed', warning=message or None)
                if message:
                    print(message, file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--usb', action='store_true', help='Unmount the Denver disk and run the native card index')
    parser.add_argument('--max-sectors', type=int, default=8192, help='Maximum directory and FAT sector reads')
    args = parser.parse_args()
    if not 16 <= args.max_sectors <= 32768:
        parser.error('--max-sectors must be between 16 and 32768')
    if not args.usb:
        build_payload()
        print('Offline RAM payload check passed. Add --usb to index the connected Denver card.')
        return 0
    results = ROOT / 'results'
    results.mkdir(exist_ok=True)
    stamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    report = results / f'{stamp}-sd-index.jsonl'
    print(f'Run report: {report}', flush=True)
    with report.open('x', encoding='utf-8') as file:
        journal = Journal(file)
        journal.record('start', mode='usb', operation='directory index', sd_writes=False,
                       flash_writes=False, max_sectors=args.max_sectors)
        try:
            catalog = live(journal, args.max_sectors)
            output = results / f'{stamp}-sd-index.json'
            with output.open('x', encoding='utf-8') as index:
                json.dump(catalog, index, indent=2, ensure_ascii=False)
                index.write('\n')
            journal.record('summary', status='complete', tracks=len(catalog['tracks']), output=str(output))
            print(f"Indexed {len(catalog['tracks']):,} audio files on the Denver's {catalog['filesystem']} card.")
            print(f'Index: {output}', flush=True)
            return 0
        except KeyboardInterrupt:
            journal.record('summary', status='interrupted', stage=journal.stage)
            return 130
        except Exception as exc:
            journal.record('error', stage=journal.stage, message=str(exc))
            journal.record('summary', status='error')
            print(f'Stopped during {journal.stage}: {exc}', file=sys.stderr, flush=True)
            return 1


if __name__ == '__main__':
    sys.exit(main())

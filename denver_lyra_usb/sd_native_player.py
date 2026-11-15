"""Load an OpenRISC player from Denver SD into RAM and service native PCM streaming."""
from __future__ import annotations

import argparse
from contextlib import redirect_stderr
from datetime import datetime, timezone
import hashlib
import io
import struct
import sys
import time

import native_player as app
from run import ROOT, Journal, checked_write
from sd_audio import CALLBACK_ADDR, CALLS, HEAP_END, HEAP_START, RATE, VOLUME_ADDR, Native, find_pcm
from sd_stream import claim_sd_device
from denver_ram_hello_trial import MAX_CHUNK, read_mem, verify_runtime
from denver_usb_ram_readonly_probe import FLASH_BIAS, RAM_BASE
from hardware_lab import clear, stock_verified
from payload import make_payload
from system_usb_probe import validate_sd_filename, verify_live_apis

APP_PATH = b'DPLAY.BIN\x00'
MAX_PCM_BYTES = 12 * RATE * 2
EXTRA_APIS = {'dcache_sync': app.DCACHE, 'icache_sync': app.ICACHE}
VERIFY_ADDRESSES = (*EXTRA_APIS.values(), app.DMA_RELOAD, app.DMA_STOP)


def read_loaded(cam, base, offset, size):
    if (not HEAP_START <= base <= HEAP_END - app.ALLOCATION or base % 64
            or not 0 <= offset <= offset + size <= app.IMAGE_BYTES):
        raise ValueError('Read outside the allocated player image')
    data = bytearray()
    for i in range(0, size, MAX_CHUNK):
        cdb = b'\xcd' + struct.pack('<III', 0x118, base + offset + i, 0xffffffff) + b'\xff' * 3
        data.extend(cam.read(cdb, min(MAX_CHUNK, size - i)))
    return bytes(data)


def state(cam, base):
    marker, *words = struct.unpack('<4s12I', read_loaded(cam, base, app.STATE, 52))
    if marker != app.MARKER:
        raise RuntimeError('SD-loaded application did not write its execution marker')
    names = ('slot', 'bytes_left', 'buffers_filled', 'buffers_queued', 'status', 'reload_irqs', 'end_irqs',
             'missed_refills', 'gain', 'raw_key', 'signed_key', 'read_error')
    return dict(zip(names, words))


def live(filename, gain, program, journal):
    cam = native = None
    slot = base = None
    dirty = app_entered = False
    saved_callback = saved_gain = None
    restored = None
    status = 'error'

    def open_file(name):
        result = native.call('sd_open', native.data_addr, 1, extra=name)
        if not 0 <= result <= 3:
            raise RuntimeError(f"Could not open {name.rstrip(bytes(1)).decode('ascii')} on Denver SD ({result})")
        return result

    try:
        journal.begin('verify-stock-and-device')
        stock = stock_verified()
        cam = claim_sd_device(journal)
        journal.begin('verify-live-firmware')
        verify_runtime(cam, stock)
        verify_live_apis(cam, stock, CALLS)
        for address in VERIFY_ADDRESSES:
            off = address - RAM_BASE + FLASH_BIAS
            if read_mem(cam, address, 24) != stock[off:off + 24]:
                raise RuntimeError(f'Stock cache or audio routine differs at {address:#x}')
        bootstrap, meta = make_payload()
        journal.begin('upload-ram-bootstrap')
        dirty = True
        checked_write(cam, 0, bootstrap, journal)
        native = Native(cam, journal, meta['text_offset'], EXTRA_APIS)
        native.expect(0, 'audio_status')
        saved_callback = struct.unpack('<I', read_mem(cam, CALLBACK_ADDR, 4))[0]
        saved_gain = read_mem(cam, VOLUME_ADDR, 1)[0]
        if saved_gain > 90:
            raise RuntimeError('Stock gain is outside its known range')

        slot = open_file(APP_PATH)
        native.expect(app.IMAGE_BYTES, 'sd_size', slot)
        address = native.call('heap_alloc', app.ALLOCATION, 4)
        if not HEAP_START <= address <= HEAP_END - app.ALLOCATION or address % 64:
            raise RuntimeError(f'Denver allocator returned an unexpected address: {address:#x}')
        base = address
        native.expect(app.IMAGE_BYTES, 'sd_read', slot, base, app.IMAGE_BYTES)
        native.expect(0, 'sd_close', slot)
        slot = None
        journal.begin('verify-sd-loaded-code')
        actual = read_loaded(cam, base, 0, app.IMAGE_BYTES)
        journal.record('loaded_from_sd', address=hex(base), bytes=len(actual), matches=actual == program,
                       sha256=hashlib.sha256(actual).hexdigest())
        if actual != program:
            raise RuntimeError('SD-loaded player differs from the local DPLAY.BIN. Replace the card copy.')
        native.call('dcache_sync', base, app.IMAGE_BYTES)
        native.call('icache_sync', base, app.IMAGE_BYTES)
        native.entries['sd_loaded_app'] = base

        slot = open_file(filename)
        file_size = native.call('sd_size', slot)

        def read_at(offset, count):
            native.expect(offset, 'sd_lseek', slot, offset, 0)
            native.expect(count, 'sd_read', slot, native.data_addr, count)
            return read_mem(cam, native.data_addr, count)

        pcm_offset, pcm_bytes = find_pcm(read_at, file_size, MAX_PCM_BYTES)
        if pcm_bytes <= app.BLOCK * app.RING:
            raise RuntimeError('Use a 16 kHz mono WAV longer than 2.05 seconds to exercise buffer refills')
        native.expect(pcm_offset, 'sd_lseek', slot, pcm_offset, 0)
        journal.record('pcm_source', file_bytes=file_size, offset=pcm_offset, bytes=pcm_bytes,
                       ring_bytes=app.BLOCK * app.RING, sample_rate=RATE)
        print('SD-loaded player verified. Listen now. Rockers adjust gain, capacitive Back stops.', flush=True)
        app_entered = True
        result = native.call('sd_loaded_app', app.START, base, native.data_addr,
                             extra=struct.pack('<III', slot, pcm_bytes, gain))
        first = state(cam, base)
        journal.record('app_executed', **first)
        if result != app.PLAYING:
            raise RuntimeError(f'Native app could not start (status {result}, read result {first["read_error"]:#x})')

        expected_seconds = pcm_bytes / (RATE * 2)
        deadline = time.monotonic() + expected_seconds + 5
        next_report = time.monotonic() + 1
        while result == app.PLAYING and time.monotonic() < deadline:
            result = native.call('sd_loaded_app', app.STEP, base)
            if time.monotonic() >= next_report:
                progress = state(cam, base)
                journal.record('stream_progress', **progress)
                print(f'Buffers queued: {progress["buffers_queued"]} | Gain: {progress["gain"]}', flush=True)
                next_report = time.monotonic() + 1
            time.sleep(.025)
        final = state(cam, base)
        journal.record('stream_end', **final)
        if result == app.STOPPED:
            status = 'back'
        elif (result == app.COMPLETE and final['bytes_left'] == 0 and final['end_irqs'] >= 1
              and final['buffers_queued'] == final['buffers_filled'] > app.RING and final['missed_refills'] == 0):
            status = 'complete'
            print(f'Native stream completed: {final["buffers_queued"]} buffers queued. Check what you heard.', flush=True)
        else:
            raise RuntimeError(f'Native stream ended with status {result} and {final["missed_refills"]} missed refills')
    except KeyboardInterrupt:
        status = 'interrupted'
    except Exception as exc:
        journal.record('error', stage=journal.stage, message=str(exc))
        print(f'Stopped during {journal.stage}: {exc}', file=sys.stderr, flush=True)
    finally:
        if native and native.pending:
            status = 'error'
            restored = False
            journal.record('cleanup_skipped', reason='native callback return unconfirmed')
            print('Power-cycle the Denver before retrying.', file=sys.stderr)
        elif cam is not None and dirty:
            try:
                if app_entered:
                    native.expect(0, 'audio_play_stop')
                    native.expect(0, 'audio_set_cb', saved_callback)
                    native.expect(0, 'audio_set_vol', saved_gain)
                    native.expect(0, 'audio_play_stop')
                if slot is not None:
                    native.expect(0, 'sd_close', slot)
                if base is not None:
                    native.expect(1, 'heap_free', base)
                journal.begin('restore-scratch')
                restored = clear(cam)
                if not restored:
                    raise RuntimeError('Scratch RAM did not read back as zero')
            except (Exception, KeyboardInterrupt) as exc:
                status = 'error'
                restored = False
                journal.record('cleanup_error', stage=journal.stage, message=str(exc))
                print(f'Could not verify cleanup. Power-cycle the Denver. {exc}', file=sys.stderr)
        if cam is not None:
            warning = io.StringIO()
            try:
                with redirect_stderr(warning):
                    cam.close()
            except Exception as exc:
                status = 'error'
                journal.record('cleanup_error', stage='release-usb', message=str(exc))
            message = warning.getvalue().strip()
            journal.record('usb_closed', warning=message or None)
            if message:
                print(message, file=sys.stderr)
        journal.record('summary', status=status, scratch_restored=restored,
                       audible_confirmation='listen on the Denver')
    return int(status == 'error')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--usb', action='store_true', help='Run the combined test on the Denver')
    parser.add_argument('--file', default='MUSIC.WAV', help='16 kHz mono PCM WAV relative to the SD card root')
    parser.add_argument('--volume', type=int, default=24, help='Initial gain (1–45)')
    args = parser.parse_args()
    if not 1 <= args.volume <= 45:
        parser.error('--volume must be between 1 and 45')
    try:
        filename = validate_sd_filename(args.file)
    except ValueError as exc:
        parser.error(str(exc))
    program, meta = app.build_player()
    if not args.usb:
        print(f'Player image: {len(program)} bytes ({meta["code_bytes"]} bytes of executable code)')
        return 0
    results = ROOT / 'results'
    results.mkdir(exist_ok=True)
    stamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    report = results / f'{stamp}-sd-native-player.jsonl'
    print(f'Run report: {report}', flush=True)
    with report.open('x', encoding='utf-8') as file:
        journal = Journal(file)
        journal.record('start', app='DPLAY.BIN', audio=args.file, sd_writes=False, flash_writes=False, **meta)
        return live(filename, args.volume, program, journal)


if __name__ == '__main__':
    sys.exit(main())

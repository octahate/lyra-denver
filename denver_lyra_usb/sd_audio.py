"""One-shot native playback of 16 kHz mono PCM WAV from the Denver SD card."""
from __future__ import annotations

import argparse
from contextlib import redirect_stderr
from datetime import datetime, timezone
import io
import struct
import sys
import time

from run import ROOT, Journal, checked_write
from sd_stream import claim_sd_device
from denver_ram_hello_trial import PAYLOAD_SIZE, SCRATCH_ADDR, read_mem, verify_runtime
from hardware_lab import clear, stock_verified
from payload import MAGIC, RESULT_OFF, make_native_call_data, make_payload
from system_usb_probe import SYMBOLS, validate_sd_filename, verify_live_apis

RATE = 16000
MAX_PCM_BYTES = 48000  # 1.5 seconds of mono signed 16-bit PCM.
CALLBACK_ADDR, VOLUME_ADDR = 0x0209E960, 0x0209E964
HEAP_START, HEAP_END = 0x02100000, 0x02200000
CALLS = ('sd_open', 'sd_size', 'sd_lseek', 'sd_read', 'sd_close', 'heap_alloc', 'heap_free',
         'audio_status', 'audio_set_cb', 'audio_set_vol', 'audio_play_start', 'audio_play_stop')


def find_pcm(read_at, file_size, max_pcm_bytes=MAX_PCM_BYTES):
    header = read_at(0, 12)
    if header[:4] != b'RIFF' or header[8:] != b'WAVE':
        raise ValueError('Expected a RIFF/WAVE file')
    end = 8 + struct.unpack_from('<I', header, 4)[0]
    if not 12 <= end <= file_size:
        raise ValueError('WAV container length is invalid')
    offset = 12
    pcm_format = None
    for _ in range(32):
        if offset + 8 > end:
            break
        kind, size = struct.unpack('<4sI', read_at(offset, 8))
        start = offset + 8
        if start + size > end:
            raise ValueError('WAV chunk extends past the container')
        if kind == b'fmt ' and size >= 16:
            pcm_format = struct.unpack('<HHIIHH', read_at(start, 16))
        elif kind == b'data':
            if pcm_format != (1, 1, RATE, RATE * 2, 2, 16):
                raise ValueError('Expected uncompressed 16 kHz mono 16-bit PCM WAV')
            length = min(size, max_pcm_bytes) & ~3
            if length < 8192:
                raise ValueError('WAV needs at least 8192 bytes of PCM data')
            return start, length
        offset = start + size + (size & 1)
    raise ValueError('WAV data chunk was not found')


class Native:
    def __init__(self, cam, journal, offset, extra_entries=None):
        self.cam = cam
        self.journal = journal
        self.offset = offset
        self.data_addr = SCRATCH_ADDR + offset + 24
        self.pending = False
        self.entries = {name: SYMBOLS[name] for name in CALLS}
        if extra_entries:
            self.entries.update(extra_entries)

    def call(self, name, r3=0, r4=0, r5=0, extra=b''):
        if name not in self.entries:
            raise ValueError(f'Unsupported native call: {name}')
        self.journal.begin(name)
        args = make_native_call_data(self.entries[name], r3, r4, r5, extra=extra)
        if self.offset + len(args) > RESULT_OFF:
            raise RuntimeError('Native call data overlaps the result')
        # Clear the result so a stale success marker cannot pass.
        checked_write(self.cam, self.offset, args.ljust(PAYLOAD_SIZE - self.offset, b'\x00'), self.journal)
        self.pending = True
        self.cam.invoke()
        self.pending = False
        marker, result = struct.unpack('<4si', read_mem(self.cam, SCRATCH_ADDR + RESULT_OFF, 8))
        self.journal.record('native_return', function=name, args=[r3, r4, r5], result=result, marker=marker.hex())
        if marker != MAGIC:
            raise RuntimeError(f'No fresh result from {name}')
        return result

    def expect(self, expected, name, *args):
        result = self.call(name, *args)
        if result != expected:
            raise RuntimeError(f'{name} returned {result}, expected {expected}')


def run_audio(filename, volume, journal, duration_s=5.0):
    cam = native = None
    slot = pcm = None
    touched_audio = dirty = False
    saved_callback = saved_volume = None
    status = 'error'
    restored = None
    max_pcm_bytes = max(8192, min(960000, int(duration_s * RATE * 2)))
    try:
        journal.begin('verify-stock-and-device')
        stock = stock_verified()
        cam = claim_sd_device(journal)
        journal.begin('verify-live-firmware')
        verify_runtime(cam, stock)
        verify_live_apis(cam, stock, CALLS)
        payload, meta = make_payload()
        journal.begin('upload-audio-ram-payload')
        dirty = True
        checked_write(cam, 0, payload, journal)
        native = Native(cam, journal, meta['text_offset'])
        native.expect(0, 'audio_status')
        saved_callback = struct.unpack('<I', read_mem(cam, CALLBACK_ADDR, 4))[0]
        saved_volume = read_mem(cam, VOLUME_ADDR, 1)[0]
        if saved_volume > 90:
            raise RuntimeError('Stock volume is outside its known range')

        slot_result = native.call('sd_open', native.data_addr, 1, extra=filename)
        if not 0 <= slot_result <= 3:
            raise RuntimeError(f'Denver could not open the WAV (return {slot_result}). Check its path on the card.')
        slot = slot_result
        file_size = native.call('sd_size', slot)
        if file_size < 12:
            raise RuntimeError(f'Denver returned an invalid file size: {file_size}')

        def read_at(offset, count):
            native.expect(offset, 'sd_lseek', slot, offset, 0)
            native.expect(count, 'sd_read', slot, native.data_addr, count)
            return read_mem(cam, native.data_addr, count)

        offset, length = find_pcm(read_at, file_size, max_pcm_bytes=max_pcm_bytes)
        prefix = read_at(offset, 16)
        journal.record('wav_validated', file_bytes=file_size, pcm_offset=offset, pcm_bytes=length,
                       first_pcm_bytes=prefix.hex(), rate=RATE, channels=1, bits=16)
        allocated = native.call('heap_alloc', length, 4)
        if not (HEAP_START <= allocated <= HEAP_END - length and allocated % 4 == 0):
            raise RuntimeError(f'Allocator did not return a validated Denver RAM buffer: {allocated:#x}')
        pcm = allocated
        native.expect(offset, 'sd_lseek', slot, offset, 0)
        for done in range(0, length, 4096):
            count = min(4096, length - done)
            native.expect(count, 'sd_read', slot, pcm + done, count)
        native.expect(0, 'sd_close', slot)
        slot = None
        journal.record('pcm_ready', address=hex(pcm), bytes=length, source='native SD reads')

        # The stock ISR stops on completion when no refill callback is installed.
        touched_audio = True
        native.expect(0, 'audio_set_cb', 0)
        native.expect(0, 'audio_set_vol', volume)
        duration_actual = round(length / (RATE * 2), 2)
        print(f'Playing {filename.rstrip(b"\\x00").decode("ascii")} ({duration_actual}s, vol={volume}) through Denver speaker now...', flush=True)
        native.expect(0, 'audio_play_start', RATE, pcm, length)
        time.sleep(duration_actual + .15)
        status = 'callback_complete'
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
                if slot is not None:
                    native.expect(0, 'sd_close', slot)
                if touched_audio:
                    native.expect(0, 'audio_play_stop')
                    native.expect(0, 'audio_set_cb', saved_callback)
                    native.expect(0, 'audio_set_vol', saved_volume)
                    native.expect(0, 'audio_play_stop')
                if pcm is not None:
                    result = native.call('heap_free', pcm)
                    if result != 1:
                        raise RuntimeError(f'Heap free did not confirm success ({result})')
                journal.begin('restore-scratch')
                restored = clear(cam)
                if not restored:
                    raise RuntimeError('Scratch RAM did not read back as all zeroes')
            except (Exception, KeyboardInterrupt) as exc:
                status = 'error'
                restored = False
                journal.record('cleanup_error', stage=journal.stage, message=str(exc))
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
        journal.record('summary', status=status, scratch_restored=restored, audible_confirmation='listen on device')
    if status == 'callback_complete':
        print('Denver playback and stop callbacks returned. Check whether you heard the clip.', flush=True)
    return int(status == 'error')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--usb', action='store_true', help='Run on the connected Denver')
    parser.add_argument('--file', default='DENVER.WAV', help='WAV path relative to the Denver SD card root')
    parser.add_argument('--volume', type=int, default=28, help='Initial Denver gain setting (1–45, default 28)')
    parser.add_argument('--seconds', type=float, default=5.0, help='Playback duration in seconds (1.0–30.0, default 5.0)')
    args = parser.parse_args()
    if not 1 <= args.volume <= 45:
        parser.error('--volume must be between 1 and 45')
    if not 0.5 <= args.seconds <= 30.0:
        parser.error('--seconds must be between 0.5 and 30.0')
    try:
        filename = validate_sd_filename(args.file)
    except ValueError as exc:
        parser.error(str(exc))
    if not args.usb:
        payload, meta = make_payload()
        assert len(payload) == PAYLOAD_SIZE and meta['text_offset'] < RESULT_OFF
        print('Offline payload check passed. Add --usb for a connected Denver.')
        return 0
    results = ROOT / 'results'
    results.mkdir(exist_ok=True)
    stamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    report = results / f'{stamp}-sd-audio.jsonl'
    print(f'Run report: {report}', flush=True)
    with report.open('x', encoding='utf-8') as file:
        journal = Journal(file)
        journal.record('start', sd_path=args.file, volume=args.volume, seconds=args.seconds, sd_writes=False, flash_writes=False)
        return run_audio(filename, args.volume, journal, duration_s=args.seconds)


if __name__ == '__main__':
    sys.exit(main())

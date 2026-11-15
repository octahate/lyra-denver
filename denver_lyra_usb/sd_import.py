"""Import named tracks from the Denver's physical SD card into a Lyra card image."""
from __future__ import annotations

import argparse
from contextlib import redirect_stderr
from datetime import datetime, timezone
import hashlib
import io
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from run import ROOT, Journal, checked_write
from emulator_bridge import DENVER_SD_IMAGE
from sd_stream import BLOCK, BUFFER, CALLS, READ, SIZE, Stream, build_payload, claim_sd_device
from denver_ram_hello_trial import SCRATCH_ADDR, read_mem, verify_runtime
from hardware_lab import clear, stock_verified
from system_usb_probe import validate_sd_filename, verify_live_apis

MAX_IMPORT = 24 * 1024 * 1024
AUDIO_SUFFIXES = {'.aac', '.aif', '.aifc', '.aiff', '.flac', '.m4a', '.mp3', '.ogg', '.opus', '.wav'}


def export_track(stream, filename, output, remaining, journal):
    journal.begin('native-open-track')
    stream.open(validate_sd_filename(filename))
    expected = stream.invoke(SIZE)
    journal.record('native_track_size', path=filename, bytes=expected)
    if not 0 < expected <= remaining:
        raise RuntimeError(f'Card file size {expected:,} bytes is invalid or exceeds the remaining 24 MiB import budget')
    journal.begin('native-read-track')
    digest = hashlib.sha256()
    size = 0
    started = time.monotonic()
    next_progress = started + 2
    with output.open('xb') as target:
        while size < expected:
            result = stream.invoke(READ)
            if result != min(BLOCK, expected - size):
                raise RuntimeError(f'Denver read returned {result} at byte {size} of {expected}')
            data = read_mem(stream.cam, SCRATCH_ADDR + BUFFER, result)
            target.write(data)
            digest.update(data)
            size += result
            if time.monotonic() >= next_progress:
                print(f'  {filename}: {size:,} bytes from Denver RAM', flush=True)
                journal.record('track_progress', path=filename, bytes=size)
                next_progress = time.monotonic() + 2
    stream.close()
    journal.record('track_exported', path=filename, bytes=size, sha256=digest.hexdigest(),
                   duration_s=round(time.monotonic() - started, 3))
    print(f'Read {filename}: {size:,} bytes from Denver SD.', flush=True)
    return size


def extract_tracks(filenames, directory, journal):
    cam = stream = None
    dirty = False
    paths = []
    remaining = MAX_IMPORT
    try:
        journal.begin('verify-stock-and-device')
        stock = stock_verified()
        cam = claim_sd_device(journal)
        journal.begin('verify-live-firmware')
        verify_runtime(cam, stock)
        verify_live_apis(cam, stock, (*CALLS, 'sd_size'))
        journal.begin('upload-sd-ram-payload')
        dirty = True
        checked_write(cam, 0, build_payload(with_size=True), journal)
        stream = Stream(cam, journal)
        for filename in filenames:
            target = directory / Path(filename).name
            remaining -= export_track(stream, filename, target, remaining, journal)
            paths.append(target)
    finally:
        if cam is not None:
            try:
                if stream is not None and stream.pending:
                    journal.record('cleanup_skipped', reason='native callback return unconfirmed')
                    print('Power-cycle the Denver before retrying.', file=sys.stderr)
                elif dirty:
                    if stream is not None:
                        stream.close()
                    restored = clear(cam)
                    journal.record('scratch_restore', verified=restored)
                    if not restored:
                        raise RuntimeError('Scratch RAM did not read back as zero. Power-cycle the Denver.')
            finally:
                notice = io.StringIO()
                with redirect_stderr(notice):
                    cam.close()
                warning = notice.getvalue().strip()
                journal.record('usb_closed', warning=warning or None)
                if warning:
                    print(warning, file=sys.stderr)
    return paths


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('files', nargs='*', default=['DENVER.WAV'],
                        help='Existing audio paths relative to the Denver SD card root (default DENVER.WAV)')
    args = parser.parse_args()
    node = shutil.which('node') or next((str(path) for path in
                                        (Path('/opt/homebrew/bin/node'), Path('/usr/local/bin/node'))
                                        if path.is_file()), None)
    if node is None:
        parser.error('Node.js is required to build the Lyra virtual SD image')
    names = set()
    for filename in args.files:
        try:
            validate_sd_filename(filename)
        except ValueError as exc:
            parser.error(str(exc))
        name = Path(filename).name
        if Path(name).suffix.lower() not in AUDIO_SUFFIXES:
            parser.error(f'Expected a Lyra audio file: {filename}')
        if name.casefold() in names:
            parser.error(f'Two tracks would have the same name on the virtual card: {name}')
        names.add(name.casefold())

    results = ROOT / 'results'
    results.mkdir(exist_ok=True)
    stamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    report = results / f'{stamp}-sd-import.jsonl'
    print(f'Run report: {report}', flush=True)
    with report.open('x', encoding='utf-8') as file:
        journal = Journal(file)
        journal.record('start', files=args.files, source='native Denver SD reads', sd_writes=False)
        try:
            with tempfile.TemporaryDirectory(prefix='.sd-import-', dir=ROOT) as tmp:
                directory = Path(tmp)
                paths = extract_tracks(args.files, directory, journal)
                journal.begin('build-lyra-virtual-card')
                temporary_card = directory / 'card.img'
                subprocess.run([node, str(ROOT / 'seed_card.mjs'), str(temporary_card), *map(str, paths)], check=True)
                temporary_card.replace(DENVER_SD_IMAGE)
            journal.record('summary', status='complete', tracks=len(paths), image=str(DENVER_SD_IMAGE))
            print(f'Lyra virtual SD snapshot: {DENVER_SD_IMAGE}', flush=True)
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

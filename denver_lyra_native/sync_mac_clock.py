#!/usr/bin/env python3
"""Queue the Mac's current local time for Denver's next Lyra launch."""

import argparse
from datetime import datetime
import os
from pathlib import Path
import struct


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("card", type=Path, help="Denver SD volume mounted on the Mac")
    args = parser.parse_args()
    card = args.card.resolve()
    if not card.is_mount():
        parser.error("Expected the mounted Denver SD volume")
    folder = card / "LYRA"
    storage = folder if folder.is_dir() else card
    markers = (storage / "LYRADEBUG.TXT", storage / "LYRAQTR.TXT", storage / "LYRASLOW.TXT")
    settings = (storage / "LYRAOPT0.DAT", storage / "LYRAOPT1.DAT")
    if not (any(path.is_file() for path in markers) or
            any(path.is_file() and path.read_bytes()[:8] == b"LYRAOPT1" for path in settings)):
        parser.error("Expected the mounted Denver SD volume")
    target = storage / "LYRATIME.DAT"
    if target.exists():
        previous = target.read_bytes()
        if len(previous) != 12 or previous[:4] not in (b"LYRT", b"DONE"):
            parser.error("LYRATIME.DAT already exists with unexpected contents")
    now = datetime.now().astimezone()
    request = struct.pack("<4sH6B", b"LYRT", now.year, now.month, now.day,
                          now.hour, now.minute, now.second, 0)
    staged = storage / "LYRATIME.TMP"
    with staged.open("xb") as stream:
        stream.write(request)
        stream.flush()
        os.fsync(stream.fileno())
    staged.replace(target)
    print(f"Queued Denver clock sync for {now:%Y-%m-%d %H:%M:%S %Z}")


if __name__ == "__main__":
    main()

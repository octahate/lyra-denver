#!/usr/bin/env python3
"""Prepare small RGB565 thumbnails from embedded MP3 JPEGs for Denver."""
import argparse
from pathlib import Path
import subprocess


def syncsafe(data):
    if any(byte & 128 for byte in data):
        return 0
    value = 0
    for byte in data:
        value = value * 128 + byte
    return value


def jpeg_frame(path):
    with path.open("rb") as file:
        header = file.read(10)
        if len(header) != 10 or header[:3] != b"ID3" or header[3] not in (3, 4) or header[5] & 0x80:
            return None
        version = header[3]
        end = min(path.stat().st_size, 10 + syncsafe(header[6:10]))
        if header[5] & 0x40:
            field = file.read(4)
            size = syncsafe(field) - 4 if version == 4 else int.from_bytes(field, "big")
            if size < 0 or size > end - file.tell():
                return None
            file.seek(size, 1)
        for _ in range(64):
            if file.tell() + 10 > end:
                break
            frame = file.read(10)
            size = syncsafe(frame[4:8]) if version == 4 else int.from_bytes(frame[4:8], "big")
            if not size or size > end - file.tell():
                break
            following = file.tell() + size
            if frame[:4] == b"APIC" and frame[9] == 0 and size >= 16:
                prefix = file.read(min(size, 160))
                if prefix[1:12] == b"image/jpeg\0" and prefix[0] <= 3:
                    width = 2 if prefix[0] in (1, 2) else 1
                    for at in range(13, len(prefix) - width + 1, width):
                        if prefix[at:at + width] == bytes(width):
                            start = at + width
                            if prefix[start:start + 2] == b"\xff\xd8":
                                file.seek(following - size + start)
                                return file.read(size - start)
                            break
            file.seek(following)
    return None


def thumbnail(jpeg):
    # Aspect-preserving square with padding. The device displays it as a single RGB565 image.
    result = subprocess.run(
        ["ffmpeg", "-v", "error", "-f", "mjpeg", "-i", "pipe:0",
         "-vf", "scale=64:64:force_original_aspect_ratio=decrease,pad=64:64:(ow-iw)/2:(oh-ih)/2",
         "-frames:v", "1", "-pix_fmt", "rgb565le", "-f", "rawvideo", "pipe:1"],
        input=jpeg, capture_output=True,
    )
    if result.returncode or len(result.stdout) != 64 * 64 * 2:
        return None
    return b"ART1" + bytes((64, 64, 0, 0)) + result.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    created = 0
    for path in args.source.rglob("*"):
        if path.suffix.lower() != ".mp3" or path.name.startswith("._"):
            continue
        jpeg = jpeg_frame(path)
        if not jpeg:
            continue
        fingerprint = 2166136261 ^ len(jpeg)
        for byte in jpeg[:512]:
            fingerprint = ((fingerprint ^ byte) * 16777619) & 0xffffffff
        target = args.output / f"{fingerprint:08X}.RGB"
        if target.exists():
            continue
        pixels = thumbnail(jpeg)
        if pixels:
            target.write_bytes(pixels)
            created += 1
    print(f"Created {created} Denver artwork thumbnails")


if __name__ == "__main__":
    main()

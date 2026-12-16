#!/usr/bin/env python3
"""Build the load-on-demand FLAC capsule and its loader constants."""
from pathlib import Path
import struct
import sys

from pack_flash import FLAC_FLASH, FONT_FLASH, align, capsule

elf, output, header = map(Path, sys.argv[1:])
payload = capsule(elf.read_bytes(), compressed=False)
if len(payload) > FONT_FLASH - FLAC_FLASH:
    raise ValueError("FLAC capsule exceeds its reserved flash region")
image, memory, entry, relocations, checksum, body, _ = struct.unpack_from("<7I", payload, 4)
defines = {
    "FLASH": FLAC_FLASH, "IMAGE_BYTES": image, "MEMORY_BYTES": memory, "ENTRY": entry,
    "RELOCATIONS": relocations, "DIGEST": checksum, "BODY_BYTES": body, "PADDED_BYTES": align(body, 16),
}
output.write_bytes(payload)
header.write_text("".join(f"#define FLAC_{key} {value}u\n" for key, value in defines.items()))

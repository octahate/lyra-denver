#!/usr/bin/env python3
"""Build the load-on-demand AAC-LC capsule and its loader constants."""
from pathlib import Path
import struct
import sys

from pack_flash import AAC_FLASH, FLAC_FLASH, align, capsule

elf, output, header = map(Path, sys.argv[1:])
payload = capsule(elf.read_bytes(), compressed=False)
if len(payload) > FLAC_FLASH - AAC_FLASH:
    raise ValueError(f"AAC capsule ({len(payload)} B) exceeds its reserved flash region ({FLAC_FLASH - AAC_FLASH} B)")
image, memory, entry, relocations, checksum, body, _ = struct.unpack_from("<7I", payload, 4)
defines = {
    "FLASH": AAC_FLASH, "IMAGE_BYTES": image, "MEMORY_BYTES": memory, "ENTRY": entry,
    "RELOCATIONS": relocations, "DIGEST": checksum, "BODY_BYTES": body, "PADDED_BYTES": align(body, 16),
}
output.write_bytes(payload)
header.write_text("".join(f"#define AAC_{key} {value}u\n" for key, value in defines.items()))
print(f"AAC capsule: {len(payload):,} B (image {image:,} B, mem {memory:,} B, relocs {relocations})")

"""Reject objects that schedule work in a branch delay slot."""
from pathlib import Path
import struct
import sys

BRANCHES = {0, 1, 3, 4, 0x11, 0x12}

for name in sys.argv[1:]:
    data = Path(name).read_bytes()
    if data[:7] != b"\x7fELF\x01\x01\x01" or struct.unpack_from("<H", data, 18)[0] != 92:
        raise SystemExit(f"{name}: expected a little-endian OpenRISC ELF")
    table, flags = struct.unpack_from("<II", data, 32)
    stride, sections = struct.unpack_from("<HH", data, 46)
    for i in range(sections):
        attributes, _, offset, size = struct.unpack_from("<IIII", data, table + i * stride + 8)
        if attributes & 4 == 0 or not size:
            continue
        if flags & 1 == 0:
            raise SystemExit(f"{name}: missing OpenRISC no-delay ELF flag")
        code = tuple(word for word, in struct.iter_unpack("<I", data[offset:offset + size]))
        for j, word in enumerate(code):
            if word >> 26 in BRANCHES and (j + 1 == len(code) or code[j + 1] != 0x15000000):
                raise SystemExit(f"{name}: branch at section {i}, offset {j * 4:#x} lacks a nop")
    print(f"{name}: Denver OpenRISC code format passed")

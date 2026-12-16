#!/usr/bin/env python3
"""Pack a self-contained little-endian Lyra ELF into the fingerprinted Denver ROM."""
import argparse
import ctypes
import ctypes.util
import hashlib
from pathlib import Path
import struct
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parent
STOCK = ROOT.parent / "denver-kmp284-flash-pass1.bin"
STOCK_HASH = "d61167603defa3fd8fc61ddb0d73da723b142391d64a4b216ab06c9cf6136acb"
FLASH_END = 0x800000
LOADER_FLASH = 0x739000
APP_FLASH = 0x73A000
AAC_FLASH = 0x7A4000
FLAC_FLASH = 0x7C0000
FONT_FLASH = 0x7C4000
ALAC_FLASH = 0x7FC000
STUB_FLASH = 0x7FE88
STUB_RAM = 0x0207DE88
STUB_CODE_LIMIT = 720
STUB_STATE_BYTES = 8
STUB_FLASH_CAPACITY = 792
GAME_ENTRY = 0x0201CA58
GAME_DISPATCH = (0x07D9B4, 0x07DB04)
GAME_CLEAR_BG_CALL = 0x0201CA78
GAME_CLEAR_BG_FLASH = STUB_FLASH + GAME_CLEAR_BG_CALL - STUB_RAM
GAME_HOOK = 0x0201CA8C
GAME_RETURN = 0x0201CB78
POST_GAME_CALL = 0x0201F254
POST_GAME_FLASH = STUB_FLASH + POST_GAME_CALL - STUB_RAM
GAME_DISPLAY_CLEANUP = 0x0201F094
GAME_DISPLAY_RESET = 0x0201F174
GAME_HOOK_FLASH = STUB_FLASH + GAME_HOOK - STUB_RAM
MUSIC_HOOK = 0x0201738C
MUSIC_HOOK_FLASH = STUB_FLASH + MUSIC_HOOK - STUB_RAM
VOCABULARY_DISPATCH_FLASH = 0x07D790
BACK_DISPATCH = 0x02006944
BACK_DISPATCH_FLASH = STUB_FLASH + BACK_DISPATCH - STUB_RAM
MAX_MEMORY = 0x200000
HEAP_ALIGNMENT = 64
VERSION_FLASH = 0x364985
RESOURCE_TABLE = 0x099A00
VERSION_RESOURCE = 132
STOCK_VERSION = b"Ax3295B-V1.0"
LYRA_VERSION = b"Ax3295B-LY35"
ICON_DIR = ROOT / "assets/icons"
SYSTEM_THEME = ROOT / "assets/system_theme.zip"


def resource_slot(stock, resource_id):
    if not 0 <= resource_id < 204:
        raise ValueError(f"Invalid Denver resource {resource_id}")
    relative, size = struct.unpack_from("<II", stock, RESOURCE_TABLE + resource_id * 8)
    offset = RESOURCE_TABLE + relative
    if offset < RESOURCE_TABLE + 204 * 8 or not 0 < size <= LOADER_FLASH - offset:
        raise ValueError(f"Invalid flash slot for Denver resource {resource_id}")
    return offset, size


def patch_system_icons(image, stock):
    if not ICON_DIR.exists():
        return 0
    resource_ids = list(range(26, 32)) + list(range(49, 75))
    patched_count = 0
    for res_id in resource_ids:
        bmp_path = ICON_DIR / f"res_{res_id:03d}.bmp"
        if not bmp_path.exists():
            continue
        pos, slot_size = resource_slot(stock, res_id)
        bmp_data = bmp_path.read_bytes()
        if len(bmp_data) > slot_size:
            raise ValueError(f"Icon {bmp_path.name} ({len(bmp_data)} bytes) exceeds slot size ({slot_size} bytes)")
        image[pos:pos + slot_size] = bmp_data.ljust(slot_size, b"\x00")
        patched_count += 1
    return patched_count


def patch_system_theme(image, stock):
    with ZipFile(SYSTEM_THEME) as archive:
        for entry in archive.infolist():
            resource_id = int(Path(entry.filename).stem)
            if resource_id in (50, 130):
                continue  # Keep the Audiobook icon (res_050) and stock label visible.
            if resource_id != 50 and resource_id in (*range(26, 32), *range(49, 75), VERSION_RESOURCE):
                raise ValueError(f"Theme would overwrite reserved resource {resource_id}")
            offset, capacity = resource_slot(stock, resource_id)
            if not 0 < entry.file_size <= capacity:
                raise ValueError(f"Theme resource {resource_id} exceeds its stock slot")
            payload = archive.read(entry)
            if stock[offset:offset + 2] == b"\xff\xd8":
                if not payload.startswith(b"\xff\xd8") or not payload.endswith(b"\xff\xd9"):
                    raise ValueError(f"Theme resource {resource_id} is not a complete JPEG")
                # Denver passes this length to its JPEG decoder. Keep the
                # original address and end the declared payload at EOI.
                struct.pack_into("<I", image, RESOURCE_TABLE + resource_id * 8 + 4, len(payload))
            elif len(payload) != capacity:
                raise ValueError(f"Theme resource {resource_id} changes its stock size")
            image[offset:offset + capacity] = payload.ljust(capacity, b"\x00")


def digest(data):
    value = 2166136261
    for byte in data:
        value = ((value ^ byte) * 16777619) & 0xFFFFFFFF
    return value


def align(value, boundary):
    return (value + boundary - 1) & -boundary


def branch(instruction, source, target):
    delta = target - source
    if delta % 4 or not -(1 << 27) <= delta < (1 << 27):
        raise ValueError("Unaligned or out-of-range OpenRISC jump")
    return instruction << 26 | ((delta // 4) & 0x3ffffff)


def patch_stock_ui(image, stock):
    cleanup = STUB_FLASH + GAME_DISPLAY_CLEANUP - STUB_RAM
    entry = struct.unpack_from("<9I", stock, cleanup)
    if entry != (0xa46300ff, 0xd7e14ffc, 0xd7e10ff0, 0xd7e117f4, 0xd7e177f8,
                 0xbc030000, 0x9c21ffd8, 0x10000003, 0x9c600001):
        raise ValueError("Stock game display cleanup has moved")
    # Preserve the stock flag 0 and 1 paths. Lyra passes 2 to enter the
    # display reset with the original stack frame, skipping sound and text.
    struct.pack_into("<9I", image, cleanup,
                     *entry[1:5], entry[6], 0xbc030002,
                     branch(4, GAME_DISPLAY_CLEANUP + 24, GAME_DISPLAY_RESET),
                     entry[5], branch(4, GAME_DISPLAY_CLEANUP + 32, 0x0201F0BC))

    # Both carousel draw paths pass the text luminance to the stock font.
    # Light Glossy Pink Y2K wallpapers keep stock dark text (0x00) for crisp legibility.
    for address in (0x02016FC8, 0x020170B0):
        offset = STUB_FLASH + address - STUB_RAM
        if struct.unpack_from("<I", stock, offset)[0] != 0x9d000000:
            raise ValueError("Stock launcher text draw has moved")
        struct.pack_into("<I", image, offset, 0x9d000000)


def patch_stock_usb(image, stock):
    enter, tick = 0x0200E4F4, 0x0200E780
    for name, address, end in (("enter", enter, 0x0200E53C),
                               ("tick", tick, 0x0200E86C)):
        code = (ROOT / "build" / f"stock_usb_{name}.bin").read_bytes()
        if not code or len(code) > end - address or len(code) % 4:
            raise ValueError(f"USB {name} code exceeds its stock slot")
        offset = STUB_FLASH + address - STUB_RAM
        image[offset:offset + len(code)] = code

    # Route the three unused USB events to the remaining stock no-op.
    for slot, original in ((0x08E718, enter), (0x08E720, enter + 24),
                           (0x08E728, enter + 48)):
        if struct.unpack_from("<I", stock, slot)[0] != original:
            raise ValueError("Stock USB event table has moved")
        struct.pack_into("<I", image, slot, 0x0200E53C)

    # Stock has already classified this as a data cable and stopped other
    # media in the event handler. Open USB Device (12) with Mass Storage (0).
    address = 0x02006F70
    offset = STUB_FLASH + address - STUB_RAM
    if struct.unpack_from("<4I", stock, offset) != (
            0x18600208, 0x9c800000, 0xa863d16c, branch(1, address + 12, 0x02013E88)):
        raise ValueError("Stock USB mode prompt has moved")
    struct.pack_into("<4I", image, offset, 0x9c60000c, 0x9c800000,
                     branch(1, address + 8, 0x02007498), 0x15000000)

    address = 0x0200E758
    offset = STUB_FLASH + address - STUB_RAM
    if struct.unpack_from("<3I", stock, offset) != (
            0x18600208, 0xa863c6fc, branch(1, address + 8, 0x020067DC)):
        raise ValueError("Stock USB screen registration has moved")
    struct.pack_into("<3I", image, offset, branch(1, address, enter), 0x15000000, 0x15000000)


def compress(payload):
    name = ctypes.util.find_library("lz4")
    if not name:
        return payload, 0
    lib = ctypes.CDLL(name)
    lib.LZ4_compressBound.argtypes = [ctypes.c_int]
    lib.LZ4_compressBound.restype = ctypes.c_int
    lib.LZ4_compress_default.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
    lib.LZ4_compress_default.restype = ctypes.c_int
    capacity = lib.LZ4_compressBound(len(payload))
    output = ctypes.create_string_buffer(capacity)
    size = lib.LZ4_compress_default(ctypes.c_char_p(bytes(payload)), output, len(payload), capacity)
    if 0 < size < len(payload):
        return output.raw[:size], 1
    return payload, 0


def application_layout(elf):
    if elf[:7] != b"\x7fELF\x01\x01\x01":
        raise ValueError("Expected a little-endian ELF32 application")
    kind, machine, _, entry, program_table, section_table, flags = struct.unpack_from("<HHIIIII", elf, 16)
    program_stride, program_count, section_stride, section_count = struct.unpack_from("<4H", elf, 42)
    if (kind, machine, flags & 1) != (3, 92, 1) or program_stride != 32 or section_stride != 40:
        raise ValueError("Expected a position-independent OpenRISC application with no delay slots")

    segments = []
    dynamic = []
    for i in range(program_count):
        segment = struct.unpack_from("<8I", elf, program_table + i * program_stride)
        ptype, offset, address, _, filesz, memsz, permissions, _ = segment
        if ptype in (3, 7):
            raise ValueError("The Denver loader cannot use an interpreter or TLS")
        if ptype == 2:
            dynamic.extend(struct.iter_unpack("<II", elf[offset:offset + filesz]))
        if ptype == 1 and memsz:
            if not filesz <= memsz or address + memsz > MAX_MEMORY or offset + filesz > len(elf):
                raise ValueError("Application segment exceeds the Denver load bounds")
            segments.append((address, offset, filesz, memsz, permissions))
    segments.sort()
    if (not segments or segments[0][0] != 0 or entry % 4 or
            any(a[0] + a[3] > b[0] for a, b in zip(segments, segments[1:])) or
            not any(address <= entry < address + filesz and perm & 1
                    for address, _, filesz, _, perm in segments)):
        raise ValueError("Invalid Denver application layout or entry point")
    if any(tag == 1 for tag, _ in dynamic):
        raise ValueError("Application requires a shared library")

    image = bytearray(align(max(address + filesz for address, _, filesz, _, _ in segments if filesz), 4))
    memory = max(len(image), max(address + memsz for address, _, _, memsz, _ in segments))
    for address, offset, filesz, _, _ in segments:
        image[address:address + filesz] = elf[offset:offset + filesz]

    sections = [
        struct.unpack_from("<10I", elf, section_table + i * section_stride)
        for i in range(section_count)
    ]
    relocations = {}
    for _, stype, sflags, _, offset, size, _, _, _, stride in sections:
        if stype not in (4, 9) or not sflags & 2:
            continue
        if stype != 4 or stride != 12 or offset + size > len(elf):
            raise ValueError("Expected explicit-addend relocations")
        for target, rtype, addend in struct.iter_unpack("<III", elf[offset:offset + size]):
            if (rtype != 21 or target in relocations or target % 4 or addend > memory or
                    not any(address <= target and target + 4 <= address + filesz and perm & 2
                            for address, _, filesz, _, perm in segments)):
                raise ValueError(f"Unsupported application relocation at {target:#x}, type {rtype:#x}")
            relocations[target] = addend

    # The Denver loader does its own relocation and never reads ELF headers
    # or dynamic symbol tables. Drop a whole, aligned prefix only when no
    # runtime section or relocation refers to it.
    loader_metadata = {3, 4, 5, 11, 0x6ffffff6}  # string, RELA, hash, dynsym, GNU hash
    runtime_sections = [section for section in sections
                        if section[2] & 2 and section[5] and section[1] not in loader_metadata]
    if runtime_sections and all(section[8] <= HEAP_ALIGNMENT for section in runtime_sections):
        first = min([entry, *relocations, *relocations.values(),
                     *(section[3] for section in runtime_sections)])
        prefix = first & -HEAP_ALIGNMENT
        if prefix:
            image = image[prefix:]
            memory -= prefix
            entry -= prefix
            relocations = {target - prefix: addend - prefix for target, addend in relocations.items()}

    return image, memory, entry, relocations


def capsule(elf, *, compressed=True):
    image, memory, entry, relocations = application_layout(elf)
    body = image + b"".join(struct.pack("<II", *item) for item in sorted(relocations.items()))
    if len(body) > MAX_MEMORY:
        raise ValueError("Application and relocations exceed the Denver RAM load bounds")
    stored, codec = compress(body) if compressed else (body, 0)
    padded = align(len(stored), 16)
    if APP_FLASH + 32 + padded > FLASH_END:
        raise ValueError("Application and relocations exceed the erased flash region")
    header = struct.pack("<4s7I", b"LYR2", len(image), memory, entry, len(relocations),
                         digest(body), len(stored), codec)
    return header + stored.ljust(padded, b"\0")


def pack(stock, trampoline, loader, application, *, installer=False, alac=b"", aac=b"", flac=b"", font_pack=b""):
    if len(stock) != FLASH_END or hashlib.sha256(stock).hexdigest() != STOCK_HASH:
        raise ValueError("The input is not the verified 8 MiB stock Denver dump")
    if (not 0 < len(trampoline) <= STUB_CODE_LIMIT or len(trampoline) % 4 or
            not 0 < len(loader) <= APP_FLASH - LOADER_FLASH or len(loader) % 512):
        raise ValueError("Denver loader lengths exceed their reserved ranges")
    if not 32 <= len(application) <= AAC_FLASH - APP_FLASH or application[:4] != b"LYR2" or len(application) % 16:
        raise ValueError("Application capsule is outside its flash range")
    if aac and (not 32 <= len(aac) <= FLAC_FLASH - AAC_FLASH or aac[:4] != b"LYR2" or len(aac) % 16):
        raise ValueError("AAC capsule is outside its flash range")
    if flac and (not 32 <= len(flac) <= FONT_FLASH - FLAC_FLASH or flac[:4] != b"LYR2" or len(flac) % 16):
        raise ValueError("FLAC capsule is outside its flash range")
    if font_pack and (not 32 <= len(font_pack) <= ALAC_FLASH - FONT_FLASH or font_pack[:4] != b"DFN1" or len(font_pack) % 16):
        raise ValueError("Flash font pack is outside its flash range")
    if alac and (not 32 <= len(alac) <= FLASH_END - ALAC_FLASH or alac[:4] != b"LYR2" or len(alac) % 16):
        raise ValueError("ALAC capsule is outside its flash range")
    if stock[STUB_FLASH:STUB_FLASH + STUB_FLASH_CAPACITY] != bytes(STUB_FLASH_CAPACITY):
        raise ValueError("Stock trampoline region is not empty")
    if stock[LOADER_FLASH:] != b"\xff" * (FLASH_END - LOADER_FLASH):
        raise ValueError("Stock application flash region is not erased")
    for table in GAME_DISPATCH:
        if struct.unpack_from("<I", stock, table)[0] != GAME_ENTRY:
            raise ValueError("The stock Game 4 callback has moved")
    if struct.unpack_from("<4I", stock, GAME_HOOK_FLASH) != (
            0x18600001, 0x9c800020, 0xa8632c00, 0x0400b947):
        raise ValueError("The stock Game 4 work-buffer allocation has moved")
    if struct.unpack_from("<2I", stock, MUSIC_HOOK_FLASH) != (0x9c600006, 0x0000002c):
        raise ValueError("The stock Music menu launcher has moved")
    if struct.unpack_from("<I", stock, VOCABULARY_DISPATCH_FLASH)[0] != 0x020173E8:
        raise ValueError("The stock vocabulary menu dispatch has moved")

    # 1. Hook the Music icon on the Denver Main Menu (Icon 2) to our trampoline:
    # It sets music_flag = 1 and calls app_switch(14, 4) to launch Game 4.
    hook_music = struct.pack("<2I", branch(0, MUSIC_HOOK, STUB_RAM), 0x15000000)

    # 2. Hook Game 4 (Snake) at GAME_HOOK to our dispatcher (STUB_RAM + 0x20):
    # If music_flag == 1, it runs Lyra cleanly and returns to the menu on exit.
    # If music_flag == 0, it runs the original stock Snake game completely intact.
    hook_game = struct.pack("<4I", branch(0, GAME_HOOK, STUB_RAM + 0x20),
                            0x15000000, 0x15000000, 0x15000000)

    post_game = int((ROOT / "build/game_post_game.addr").read_text(), 16)
    if not STUB_RAM < post_game < STUB_RAM + len(trampoline):
        raise ValueError("Post-game hook is outside the launcher")
    if struct.unpack_from("<I", stock, POST_GAME_FLASH)[0] != branch(1, POST_GAME_CALL, 0x0201F1A4):
        raise ValueError("Stock post-game call has moved")
    back_filter = int((ROOT / "build/game_back_filter.addr").read_text(), 16)
    if not STUB_RAM < back_filter < STUB_RAM + len(trampoline):
        raise ValueError("Back filter is outside the launcher")
    audiobook = int((ROOT / "build/game_audiobook.addr").read_text(), 16)
    if not STUB_RAM < audiobook < STUB_RAM + len(trampoline):
        raise ValueError("Audiobook trampoline is outside the launcher")
    clear_bg = int((ROOT / "build/game_clear_bg.addr").read_text(), 16)
    if not STUB_RAM < clear_bg < STUB_RAM + len(trampoline):
        raise ValueError("Game4 clear_bg hook is outside the launcher")
    if struct.unpack_from("<I", stock, GAME_CLEAR_BG_FLASH)[0] != branch(1, GAME_CLEAR_BG_CALL, 0x0200C5A8):
        raise ValueError("Stock Game 4 background clear call has moved")
    if struct.unpack_from("<I", stock, BACK_DISPATCH_FLASH)[0] != 0xA44BFFFF:
        raise ValueError("Stock input dispatch has moved")
    image = bytearray(stock)
    patch_stock_ui(image, stock)
    patch_stock_usb(image, stock)
    struct.pack_into("<I", image, BACK_DISPATCH_FLASH, branch(0, BACK_DISPATCH, back_filter))
    struct.pack_into("<I", image, POST_GAME_FLASH, branch(1, POST_GAME_CALL, post_game))
    struct.pack_into("<I", image, GAME_CLEAR_BG_FLASH, branch(1, GAME_CLEAR_BG_CALL, clear_bg))
    image[MUSIC_HOOK_FLASH:MUSIC_HOOK_FLASH + len(hook_music)] = hook_music
    # Route the Audiobook slot to Lyra's ebook reader launch trampoline.
    struct.pack_into("<I", image, VOCABULARY_DISPATCH_FLASH, audiobook)
    image[GAME_HOOK_FLASH:GAME_HOOK_FLASH + len(hook_game)] = hook_game
    image[STUB_FLASH:STUB_FLASH + len(trampoline)] = trampoline
    image[LOADER_FLASH:LOADER_FLASH + len(loader)] = loader
    image[APP_FLASH:APP_FLASH + len(application)] = application
    if aac:
        image[AAC_FLASH:AAC_FLASH + len(aac)] = aac
    if flac:
        image[FLAC_FLASH:FLAC_FLASH + len(flac)] = flac
    if font_pack:
        image[FONT_FLASH:FONT_FLASH + len(font_pack)] = font_pack
    image[ALAC_FLASH:ALAC_FLASH + len(alac)] = alac
    patch_system_icons(image, stock)
    patch_system_theme(image, stock)
    if installer:
        relative, size = struct.unpack_from("<II", stock, RESOURCE_TABLE + VERSION_RESOURCE * 8)
        end = VERSION_FLASH + len(STOCK_VERSION)
        if ((RESOURCE_TABLE + relative, size) != (VERSION_FLASH, len(STOCK_VERSION)) or
                len(LYRA_VERSION) != size or stock[VERSION_FLASH:end] != STOCK_VERSION):
            raise ValueError("The 12-byte stock version resource has moved")
        image[VERSION_FLASH:end] = LYRA_VERSION
    return image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("application", type=Path)
    parser.add_argument("output", type=Path, help="Path to write the firmware image")
    parser.add_argument("--installer", action="store_true",
                        help="Build the unverified factory-updater candidate")
    args = parser.parse_args()
    if args.installer != (args.output.name.casefold() == "destbin.bin"):
        parser.error("Use --installer only for a DestBin.bin output")
    if args.installer and not args.output.resolve().is_relative_to(ROOT / "build"):
        parser.error("Keep the unverified updater candidate inside the local build directory")
    if args.output.exists():
        parser.error(f"Output already exists: {args.output}")
    app = capsule(args.application.read_bytes())
    trampoline = (ROOT / "build/game_entry.bin").read_bytes()
    raw_loader = (ROOT / "build/flash_loader.bin").read_bytes()
    loader = raw_loader.ljust(align(len(raw_loader), 512), b"\0")
    alac = (ROOT / "build/denver_alac_capsule.bin").read_bytes()
    aac_path = ROOT / "build/denver_aac_capsule.bin"
    aac = aac_path.read_bytes() if aac_path.exists() else b""
    flac_path = ROOT / "build/denver_flac_capsule.bin"
    flac = flac_path.read_bytes() if flac_path.exists() else b""
    font_pack_path = ROOT / "build/denver_flash_font.bin"
    font_pack = font_pack_path.read_bytes() if font_pack_path.exists() else b""
    image = pack(STOCK.read_bytes(), trampoline, loader, app, installer=args.installer, alac=alac, aac=aac, flac=flac, font_pack=font_pack)
    with args.output.open("xb") as target:
        target.write(image)
    kind = "Unverified updater candidate" if args.installer else "Review image"
    print(f"{kind}: {args.output}, SHA-256 {hashlib.sha256(image).hexdigest()}")


if __name__ == "__main__":
    main()

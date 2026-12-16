#!/usr/bin/env python3
"""Generate a compact SPI-flash multilingual 12px 1-bpp font pack (DFN1) for Denver.

Covers practical scripts outside the in-RAM Latin font (denver_unicode_12):
- Greek (U+0370..U+03FF)
- Cyrillic (U+0400..U+04FF)
- Hebrew (U+0590..U+05FF)
- Arabic (U+0600..U+06FF)
- Vietnamese / Latin Extended Additional (U+1E00..U+1EFF)
- Japanese Hiragana, Katakana, CJK Symbols & Fullwidth (U+3000..U+30FF, U+FF01..U+FF60)
- Common Chinese / Japanese CJK (GB2312 Level 1: 3,755 most common Hanzi/Kanji)
- Common Korean Hangul (KS X 1001: 2,350 standard syllables)
"""
import ctypes
import re
import struct
import sys
from pathlib import Path

from generate_lyra_unicode_12 import FT_Face, FT_Library, ft


def fnv1a(data: bytes) -> int:
    value = 2166136261
    for b in data:
        value = ((value ^ b) * 16777619) & 0xFFFFFFFF
    return value


def gb2312_level1_cjk() -> set[int]:
    """Return the 3,755 Level-1 (most common) CJK codepoints from GB2312 (zones 16..55)."""
    cps = set()
    for zone in range(16, 56):
        for pos in range(1, 95):
            raw = bytes((0xA0 + zone, 0xA0 + pos))
            try:
                ch = raw.decode("gb2312")
            except UnicodeDecodeError:
                continue
            if len(ch) == 1 and 0x4E00 <= ord(ch) <= 0x9FFF:
                cps.add(ord(ch))
    return cps


def jis_level1_kanji() -> set[int]:
    """Return the ~2,965 Level-1 Japanese Kanji from JIS X 0208 (EUC-JP zones 16..47)."""
    cps = set()
    for zone in range(16, 48):
        for pos in range(1, 95):
            raw = bytes((0xA0 + zone, 0xA0 + pos))
            try:
                ch = raw.decode("euc-jp")
            except UnicodeDecodeError:
                continue
            if len(ch) == 1 and 0x4E00 <= ord(ch) <= 0x9FFF:
                cps.add(ord(ch))
    return cps


def ksx1001_hangul() -> set[int]:
    """Return the 2,350 standard KS X 1001 Korean Hangul syllables (zones 16..40)."""
    cps = set()
    for zone in range(16, 41):
        for pos in range(1, 95):
            raw = bytes((0xA0 + zone, 0xA0 + pos))
            try:
                ch = raw.decode("euc-kr")
            except UnicodeDecodeError:
                continue
            if len(ch) == 1 and 0xAC00 <= ord(ch) <= 0xD7A3:
                cps.add(ord(ch))
    return cps


def render_glyph(face, cp: int, bpp: int = 1, max_w: int = 12, max_h: int = 12):
    if ft.FT_Get_Char_Index(face, cp) == 0:
        return None
    flags = (1 << 2) | ((1 << 16) if bpp == 2 else 0)  # FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT
    if ft.FT_Load_Char(face, cp, flags) != 0:
        return None
    slot = face.contents.glyph.contents
    bm = slot.bitmap
    w = bm.width
    h = bm.rows
    adv_w = max(1, min(15, (slot.advance.x + 32) >> 6))
    ofs_x = slot.bitmap_left
    ofs_y = slot.bitmap_top - h

    if w == 0 or h == 0:
        return adv_w, 0, 0, 0, 0, b""

    raw = ctypes.string_at(bm.buffer, h * bm.pitch)
    src_y0 = 0
    if w > max_w:
        w = max_w
    if h > max_h:
        diff = h - max_h
        ofs_y += diff // 2
        src_y0 = diff - (diff // 2)
        h = max_h

    if bpp == 2:
        total_bits = w * h * 2
        packed = bytearray((total_bits + 7) // 8)
        px_idx = 0
        for y in range(h):
            row_off = (src_y0 + y) * bm.pitch
            for x in range(w):
                val2 = (raw[row_off + x] + 42) // 85
                if val2 > 3:
                    val2 = 3
                packed[px_idx >> 2] |= val2 << (6 - (px_idx & 3) * 2)
                px_idx += 1
    else:
        total_bits = w * h
        packed = bytearray((total_bits + 7) // 8)
        bit_idx = 0
        for y in range(h):
            row_off = (src_y0 + y) * bm.pitch
            for x in range(w):
                if raw[row_off + x] >= 96:
                    packed[bit_idx >> 3] |= 0x80 >> (bit_idx & 7)
                bit_idx += 1

    ofs_x = max(-8, min(7, ofs_x))
    ofs_y = max(-8, min(7, ofs_y))
    return adv_w, w, h, ofs_x, ofs_y, bytes(packed)


def generate(output_path: Path):
    root = Path(__file__).resolve().parent
    font_dir = root / "lvgl/scripts/built_in_font"
    template_font = root.parent / "main/lyra_unicode_16.c"

    lib = FT_Library()
    if ft.FT_Init_FreeType(ctypes.byref(lib)) != 0:
        raise RuntimeError("Failed to initialize FreeType")

    def open_face(filename: str, px: int):
        face = FT_Face()
        path = str(font_dir / filename).encode("utf-8")
        if ft.FT_New_Face(lib, path, 0, ctypes.byref(face)) != 0:
            raise RuntimeError(f"Failed to load {filename}")
        ft.FT_Set_Pixel_Sizes(face, 0, px)
        return face

    djv = open_face("DejaVuSans.ttf", 12)
    shs = open_face("SourceHanSansSC-Normal.otf", 12)

    text = template_font.read_text(encoding="utf-8")
    template_cps = {int(m.group(1), 16) for m in re.finditer(r"^    /\* U\+([0-9A-F]+) ", text, re.MULTILINE)}
    in_ram = {cp for cp in template_cps if (0x20 <= cp <= 0x024F) or (0x2000 <= cp <= 0x206F) or cp in (0x2661, 0x2665)}

    sparse_map = {}

    # 1. European & Middle-Eastern scripts from DejaVuSans
    for lo, hi in (
        (0x0100, 0x024F),  # Latin Extended-A & B (Hungarian, Polish, Czech, Turkish, Baltic, etc.)
        (0x0370, 0x03FF),  # Greek
        (0x0400, 0x04FF),  # Cyrillic
        (0x0590, 0x05FF),  # Hebrew
        (0x0600, 0x06FF),  # Arabic
        (0x1E00, 0x1EFF),  # Vietnamese / Latin Extended Additional
        (0x2010, 0x203A),  # Common dashes, quotes, ellipsis, guillemets
        (0x2116, 0x2116),  # Numero sign (№)
        (0x266A, 0x266B),  # Music notes (♪ ♫)
    ):
        for cp in range(lo, hi + 1):
            if cp not in in_ram and ft.FT_Get_Char_Index(djv, cp) != 0:
                sparse_map[cp] = djv

    # 2. Japanese Kana, CJK Symbols & Fullwidth
    for lo, hi in (
        (0x3000, 0x30FF),
        (0xFF01, 0xFF60),
    ):
        for cp in range(lo, hi + 1):
            if cp not in in_ram and cp not in sparse_map and ft.FT_Get_Char_Index(shs, cp) != 0:
                sparse_map[cp] = shs

    # 3. Common CJK (GB2312 Level 1 + JIS X 0208 Level 1 Kanji) + Common Korean Hangul (KS X 1001)
    for cp in sorted(gb2312_level1_cjk() | jis_level1_kanji() | ksx1001_hangul()):
        if cp not in sparse_map and ft.FT_Get_Char_Index(shs, cp) != 0:
            sparse_map[cp] = shs

    sparse_cps = sorted(sparse_map.keys())

    # Sparse index (5 bytes/entry: uint16 cp + uint24 offset) + packed glyph records.
    # Alphabetic & Kana scripts (cp < 0x4E00) use 2-bpp smooth anti-aliasing (meta[2] |= 0x80);
    # dense 12x12 CJK/Hangul stays 1-bpp so all ~8,873 glyphs fit inside the 224 KiB flash slot.
    sparse_index = bytearray()
    sparse_data = bytearray()
    for cp in sparse_cps:
        bpp = 2 if cp < 0x4E00 else 1
        res = render_glyph(sparse_map[cp], cp, bpp=bpp, max_w=12, max_h=12)
        if res is None:
            continue
        adv_w, w, h, ofs_x, ofs_y, bits = res
        off = len(sparse_data)
        sparse_index += struct.pack("<H", cp) + off.to_bytes(3, "little")
        b0 = ((adv_w & 0x0F) << 4) | (w & 0x0F)
        b1 = ((h & 0x0F) << 4) | ((ofs_x + 8) & 0x0F)
        b2 = ((ofs_y + 8) & 0x0F) | (0x80 if bpp == 2 else 0x00)
        sparse_data += bytes((b0, b1, b2)) + bits

    sparse_count = len(sparse_index) // 5
    header_size = 32
    sparse_index_off = header_size
    sparse_data_off = sparse_index_off + len(sparse_index)
    body = bytes(sparse_index) + bytes(sparse_data)
    total_bytes = header_size + len(body)
    tail_pad = (-total_bytes) & 15
    body += b"\x00" * tail_pad
    total_bytes += tail_pad

    digest = fnv1a(body)
    header = struct.pack(
        "<4s7I",
        b"DFN1",
        sparse_count,
        sparse_index_off,
        sparse_data_off,
        total_bytes,  # hangul_off (unused)
        0,            # hangul_count = 0 (KS X 1001 Hangul is in sparse table)
        total_bytes,
        digest,
    )
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_bytes(header + body)
    print(f"Generated {output_path}: {total_bytes:,} bytes ({total_bytes / 1024:.1f} KiB) — {sparse_count:,} glyphs")


if __name__ == "__main__":
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("build/denver_flash_font.bin")
    generate(out)

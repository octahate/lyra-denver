#!/usr/bin/env python3
"""Generate lyra_unicode_12 (12 px, 2 BPP) matching Montserrat-12 metrics for Denver."""

import ctypes
import re
import sys
from pathlib import Path

# Load FreeType from system
ft = ctypes.cdll.LoadLibrary('/opt/homebrew/lib/libfreetype.dylib')

class FT_Vector(ctypes.Structure):
    _fields_ = [('x', ctypes.c_long), ('y', ctypes.c_long)]

class FT_Bitmap(ctypes.Structure):
    _fields_ = [
        ('rows', ctypes.c_uint),
        ('width', ctypes.c_uint),
        ('pitch', ctypes.c_int),
        ('buffer', ctypes.POINTER(ctypes.c_ubyte)),
        ('num_grays', ctypes.c_ushort),
        ('pixel_mode', ctypes.c_ubyte),
        ('palette_mode', ctypes.c_ubyte),
        ('palette', ctypes.c_void_p),
    ]

class FT_Glyph_Metrics(ctypes.Structure):
    _fields_ = [
        ('width', ctypes.c_long), ('height', ctypes.c_long),
        ('horiBearingX', ctypes.c_long), ('horiBearingY', ctypes.c_long),
        ('horiAdvance', ctypes.c_long),
        ('vertBearingX', ctypes.c_long), ('vertBearingY', ctypes.c_long),
        ('vertAdvance', ctypes.c_long),
    ]

class FT_GlyphSlotRec(ctypes.Structure): pass
FT_GlyphSlotRec._fields_ = [
    ('library', ctypes.c_void_p),
    ('face', ctypes.c_void_p),
    ('next', ctypes.c_void_p),
    ('glyph_index', ctypes.c_uint),
    ('generic', ctypes.c_void_p * 2),
    ('metrics', FT_Glyph_Metrics),
    ('linearHoriAdvance', ctypes.c_long),
    ('linearVertAdvance', ctypes.c_long),
    ('advance', FT_Vector),
    ('format', ctypes.c_int),
    ('bitmap', FT_Bitmap),
    ('bitmap_left', ctypes.c_int),
    ('bitmap_top', ctypes.c_int),
]

class FT_FaceRec(ctypes.Structure): pass
FT_FaceRec._fields_ = [
    ('num_faces', ctypes.c_long),
    ('face_index', ctypes.c_long),
    ('face_flags', ctypes.c_long),
    ('style_flags', ctypes.c_long),
    ('num_glyphs', ctypes.c_long),
    ('family_name', ctypes.c_char_p),
    ('style_name', ctypes.c_char_p),
    ('num_fixed_sizes', ctypes.c_int),
    ('available_sizes', ctypes.c_void_p),
    ('num_charmaps', ctypes.c_int),
    ('charmaps', ctypes.c_void_p),
    ('generic', ctypes.c_void_p * 2),
    ('bbox', ctypes.c_long * 4),
    ('units_per_EM', ctypes.c_ushort),
    ('ascender', ctypes.c_short),
    ('descender', ctypes.c_short),
    ('height', ctypes.c_short),
    ('max_advance_width', ctypes.c_short),
    ('max_advance_height', ctypes.c_short),
    ('underline_position', ctypes.c_short),
    ('underline_thickness', ctypes.c_short),
    ('glyph', ctypes.POINTER(FT_GlyphSlotRec)),
]

FT_Library = ctypes.c_void_p
FT_Face = ctypes.POINTER(FT_FaceRec)

def generate(output_path: Path):
    root = Path(__file__).resolve().parent
    font_dir = root / "lvgl/scripts/built_in_font"
    template_font = root.parent / "main/lyra_unicode_16.c"

    lib = FT_Library()
    if ft.FT_Init_FreeType(ctypes.byref(lib)) != 0:
        raise RuntimeError("Failed to initialize FreeType")

    def open_face(filename: str):
        f = FT_Face()
        p = font_dir / filename
        if ft.FT_New_Face(lib, str(p).encode("utf-8"), 0, ctypes.byref(f)) != 0:
            raise RuntimeError(f"Failed to load font {p}")
        ft.FT_Set_Pixel_Sizes(f, 0, 12)
        return f

    # Primary crisp Montserrat-Medium (matches lv_font_montserrat_12/16/28!),
    # falling back to DejaVuSans and SourceHanSansSC for any glyph Montserrat lacks.
    faces = [
        open_face("Montserrat-Medium.ttf"),
        open_face("DejaVuSans.ttf"),
        open_face("SourceHanSansSC-Normal.otf"),
    ]

    # Extract codepoints from template
    text = template_font.read_text(encoding="utf-8")
    glyph_comments = re.compile(r'^    /\* U\+([0-9A-F]+) .+ \*/\n', re.MULTILINE)
    codepoints = []
    for m in glyph_comments.finditer(text):
        cp = int(m.group(1), 16)
        # Include Lyra's favorite icons alongside the compact text face.
        if 0x20 <= cp <= 0x024F or 0x2000 <= cp <= 0x206F or cp in (0x2661, 0x2665):
            codepoints.append(cp)

    codepoints.sort()

    bitmaps = []
    metrics = ["    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0} /* id = 0 reserved */,"]
    offset = 0

    FT_LOAD_RENDER = 1 << 2
    FT_LOAD_TARGET_LIGHT = 1 << 16

    for cp in codepoints:
        face = faces[-1]
        for cand in faces:
            if ft.FT_Get_Char_Index(cand, cp) != 0:
                face = cand
                break
        ft.FT_Load_Char(face, cp, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT)
        slot = face.contents.glyph.contents
        bm = slot.bitmap
        w = bm.width
        h = bm.rows
        adv_w = slot.advance.x // 4  # 8.4 subpixel format

        if w == 0 or h == 0:
            metrics.append(f"    {{.bitmap_index = {offset}, .adv_w = {adv_w}, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0}}, /* U+{cp:04X} */")
            continue

        ofs_x = slot.bitmap_left
        ofs_y = slot.bitmap_top - h

        # Clamp offsets to int8
        if ofs_x < -128: ofs_x = -128
        if ofs_x > 127: ofs_x = 127
        if ofs_y < -128: ofs_y = -128
        if ofs_y > 127: ofs_y = 127
        if adv_w > 4095: adv_w = 4095

        raw_pixels = []
        for y in range(h):
            for x in range(w):
                val = bm.buffer[y * bm.pitch + x]
                # Map 0..255 to 0..15 (full 4-bpp smooth anti-aliasing!)
                val4 = (val * 15 + 127) // 255
                if val4 > 15: val4 = 15
                raw_pixels.append(val4)

        packed = bytearray()
        for i in range(0, len(raw_pixels), 2):
            hi = raw_pixels[i]
            lo = raw_pixels[i + 1] if i + 1 < len(raw_pixels) else 0
            packed.append((hi << 4) | lo)

        hex_bytes = ", ".join(f"0x{b:x}" for b in packed)
        bitmaps.append(f"    /* U+{cp:04X} */\n    {hex_bytes},\n")
        metrics.append(f"    {{.bitmap_index = {offset}, .adv_w = {adv_w}, .box_w = {w}, .box_h = {h}, .ofs_x = {ofs_x}, .ofs_y = {ofs_y}}},")
        offset += len(packed)

    first = codepoints[0]
    values = ",\n    ".join(
        ", ".join(str(cp - first) for cp in codepoints[i:i + 12])
        for i in range(0, len(codepoints), 12)
    )

    out = f"""/*
 * Generated 12px 4BPP smooth anti-aliased Unicode font for Denver KMP-284RO.
 * Source: Montserrat Medium + DejaVu Sans / Source Han Sans SC fallback @ 12px.
 * Total glyphs: {len(codepoints)}, total bitmap bytes: {offset}.
 */

#include "lvgl.h"

static LV_ATTRIBUTE_LARGE_CONST const uint8_t glyph_bitmap[] = {{
{"".join(bitmaps)}}};

static const lv_font_fmt_txt_glyph_dsc_t glyph_dsc[] = {{
{chr(10).join(metrics)}
}};

static const uint16_t denver_unicode_list[] = {{
    {values}
}};

static const lv_font_fmt_txt_cmap_t cmaps[] = {{
    {{
        .range_start = {first},
        .range_length = {codepoints[-1] - first + 1},
        .glyph_id_start = 1,
        .unicode_list = denver_unicode_list,
        .glyph_id_ofs_list = NULL,
        .list_length = {len(codepoints)},
        .type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY,
    }},
}};

static lv_font_fmt_txt_dsc_t font_dsc = {{
    .glyph_bitmap = glyph_bitmap,
    .glyph_dsc = glyph_dsc,
    .cmaps = cmaps,
    .kern_dsc = NULL,
    .kern_scale = 0,
    .cmap_num = 1,
    .bpp = 4,
    .kern_classes = 0,
    .bitmap_format = 0,
}};

extern const lv_font_t lv_font_montserrat_12;

const lv_font_t lyra_unicode_12 = {{
    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,
    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,
    .line_height = 15,
    .base_line = 3,
    .subpx = LV_FONT_SUBPX_NONE,
    .underline_position = -1,
    .underline_thickness = 1,
    .dsc = &font_dsc,
    .fallback = &lv_font_montserrat_12,
    .user_data = NULL,
}};
"""
    output_path.write_text(out, encoding="utf-8")
    print(f"Generated {output_path} with {len(codepoints)} glyphs ({offset} bitmap bytes)")

if __name__ == "__main__":
    out_file = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("build/denver_unicode_12.c")
    out_file.parent.mkdir(parents=True, exist_ok=True)
    generate(out_file)

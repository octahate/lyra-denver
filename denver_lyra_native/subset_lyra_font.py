#!/usr/bin/env python3
"""Keep the original Lyra glyph bitmaps and metrics for Denver's Latin UI."""

import re
import sys
from pathlib import Path


def subset(source, selected=None):
    bitmap_start = source.index("glyph_bitmap[] = {") + len("glyph_bitmap[] = {")
    bitmap_end = source.index("\n};", bitmap_start)
    glyph_start = source.index("glyph_dsc[] = {") + len("glyph_dsc[] = {")
    glyph_end = source.index("\n};", glyph_start)
    cmap_start = source.index("/*Collect the unicode lists and glyph_id offsets*/")
    cmap_end = source.index("\n};", cmap_start) + len("\n};")
    glyph_comments = re.compile(r'^    /\* U\+([0-9A-F]+) .+ \*/\n', re.MULTILINE)
    bitmap_source = source[bitmap_start:bitmap_end]
    comments = list(glyph_comments.finditer(bitmap_source))
    descriptors = re.findall(r"\{\.bitmap_index = (\d+),([^\n]+?)\}", source[glyph_start:glyph_end])
    if not comments or len(descriptors) != len(comments) + 1:
        raise ValueError("Unexpected upstream LVGL font format")

    bitmaps = []
    metrics = ["\n    {.bitmap_index = 0," + descriptors[0][1] + "},"]
    codepoints = []
    original_offset = 0
    offset = 0
    for index, comment in enumerate(comments):
        codepoint = int(comment[1], 16)
        end = comments[index + 1].start() if index + 1 < len(comments) else len(bitmap_source)
        bitmap = bitmap_source[comment.end():end]
        byte_count = len(re.findall(r"0x[0-9a-f]+", bitmap))
        expected_offset, metric = descriptors[index + 1]
        if original_offset != int(expected_offset):
            raise ValueError(f"Glyph bitmap offset mismatch at U+{codepoint:04X}")
        original_offset += byte_count
        if selected is not None and codepoint not in selected:
            continue
        if selected is None and not (0x20 <= codepoint <= 0x052F or
                0x2000 <= codepoint <= 0x27BF or
                0x3000 <= codepoint <= 0x30FF or
                0xFF00 <= codepoint <= 0xFFEF):
            continue
        codepoints.append(codepoint)
        bitmaps.append(comment[0] + bitmap)
        metrics.append(f"\n    {{.bitmap_index = {offset},{metric}}},")
        offset += byte_count

    first = codepoints[0]
    values = ",\n    ".join(
        ", ".join(str(codepoint - first) for codepoint in codepoints[i:i + 12])
        for i in range(0, len(codepoints), 12)
    )
    cmap = f"""static const uint16_t denver_unicode_list[] = {{
    {values}
}};

static const lv_font_fmt_txt_cmap_t cmaps[] = {{
    {{
        .range_start = {first}, .range_length = {codepoints[-1] - first + 1},
        .glyph_id_start = 1, .unicode_list = denver_unicode_list,
        .glyph_id_ofs_list = NULL, .list_length = {len(codepoints)},
        .type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY,
    }},
}};"""
    # The generated source puts its now-unused map data between these arrays.
    suffix = re.sub(r"\.cmap_num = \d+,", ".cmap_num = 1,", source[cmap_end:], count=1)
    if selected is not None:
        kern_start = suffix.index("/*-----------------")
        data_start = suffix.index("/*--------------------", kern_start)
        suffix = suffix[:kern_start] + suffix[data_start:]
        suffix = suffix.replace(".kern_dsc = &kern_classes", ".kern_dsc = NULL")
        suffix = suffix.replace(".kern_classes = 1", ".kern_classes = 0")
    return (source[:bitmap_start] + "\n" + "".join(bitmaps).rstrip() +
            source[bitmap_end:glyph_start] + "".join(metrics) + "\n};\n\n" + cmap + suffix)


if __name__ == "__main__":
    input_path, output_path = map(Path, sys.argv[1:3])
    selected = None
    if sys.argv[3:] == ["--app-readouts"]:
        selected = {ord(ch) for ch in " 0123456789:."} | {0xf021, 0xf04b, 0xf304}
    output_path.write_text(subset(input_path.read_text(encoding="utf-8"), selected), encoding="utf-8")

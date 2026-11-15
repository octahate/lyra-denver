#!/usr/bin/env python3
"""Render the Lyra theme into Denver's existing stock resource slots (Pillow)."""
import argparse
from functools import lru_cache
from io import BytesIO
from pathlib import Path
import struct
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from PIL import Image, ImageDraw, ImageFont, ImageOps

from pack_flash import ROOT, STOCK, STOCK_HASH, resource_slot
from hashlib import sha256

BACKGROUND = "#080c12"
SURFACE = "#101720"
RAISED = "#18212d"
DIVIDER = "#25303d"
ACCENT = "#38bdf8"
TEXT = "#ffffff"
FONT = ROOT / "lvgl/scripts/built_in_font/SourceHanSansSC-Normal.otf"

WALLPAPERS = (10, 12, 25, 32, 33, 34, 35, 42, *range(141, 152))
ART = ROOT.parent / "graphics"
PHOTOS = ROOT / "assets/wallpapers"
WALLPAPER_NAMES = ("neon", "city", "orbit", "peaks")
VOCABULARY_SCREENS = (*range(2, 8), *range(75, 111))


@lru_cache(maxsize=4)
def wallpaper_source(name):
    path = ART / "neon_sky_city_lists.png" if name == "neon" else PHOTOS / f"{name}.jpg"
    with Image.open(path) as source:
        return source.convert("RGB")


def wallpaper(name, size, strength, center=0.5):
    crop = ImageOps.fit(wallpaper_source(name), size, Image.Resampling.LANCZOS,
                        centering=(center, 0.5))
    blue = ImageOps.colorize(ImageOps.autocontrast(ImageOps.grayscale(crop), cutoff=1),
                             "#040810", "#4faeff", "#143a6c")
    return Image.blend(Image.new("RGB", size, "#080d18"), blue, strength)


def label(draw, center, text, size, color=TEXT):
    draw.text(center, text, fill=color, font=ImageFont.truetype(FONT, size), anchor="mm")


def panel(draw, bounds, fill=SURFACE, outline=DIVIDER, radius=10):
    draw.rounded_rectangle(bounds, radius=radius, fill=fill, outline=outline)


def scene(resource_id, size):
    if resource_id == 50:
        # The stock BMP compositor treats this gray as transparent.
        return Image.new("RGB", size, (140, 140, 140))
    if resource_id in WALLPAPERS or resource_id == 133 or resource_id in VOCABULARY_SCREENS:
        if 141 <= resource_id <= 151:
            index = resource_id - 141
            return wallpaper(WALLPAPER_NAMES[index % 4], size, 0.88 - (index // 4) * 0.13,
                             (0.5, 0.18, 0.82)[index // 4])
        return wallpaper("neon", size, 0.4 if resource_id not in VOCABULARY_SCREENS else 0.25)
    out = wallpaper("neon", size, 0.27)
    draw = ImageDraw.Draw(out)
    if resource_id == 1:
        label(draw, (120, 111), "Alarm", 36)
    elif resource_id == 11:
        symbols = ("7", "8", "9", "÷", "4", "5", "6", "×", "1", "2", "3", "−", "0", ".", "=", "+")
        for index, symbol in enumerate(symbols):
            x, y = 13 + index % 4 * 54, 62 + index // 4 * 54
            panel(draw, (x, y, x + 51, y + 51), RAISED if index % 4 == 3 else SURFACE)
            label(draw, (x + 26, y + 26), symbol, 30)
    elif resource_id == 15:
        for x, name in ((26, "Calendar"), (138, "Clock")):
            panel(draw, (x, 34, x + 75, 109))
            label(draw, (x + 37, 71), name, 15)
    elif 16 <= resource_id <= 24:
        # Denver uses black as the opening for the live camera image.
        out.paste("#000000", (0, 0, *size))
        draw.rounded_rectangle((8, 8, size[0] - 9, size[1] - 9), radius=12,
                               outline=RAISED, width=5)
    elif resource_id in (8, 9):
        if resource_id == 9:
            for x in range(65, 166, 20):
                draw.line((x, 219, x + 11, 219), fill=TEXT, width=2)
    elif resource_id == 46:
        panel(draw, (8, 84, 142, 259), radius=3)
        panel(draw, (148, 84, 231, 259), radius=3)
        label(draw, (193, 114), "SCORE", 12)
        label(draw, (193, 189), "NEXT", 12)
    elif resource_id in (111, 112):
        on = resource_id == 112
        panel(draw, (78, 152, 162, 308), RAISED if on else SURFACE)
        label(draw, (120, 180), "ON" if on else "OFF", 24)
        draw.ellipse((113, 218, 127, 232), fill=ACCENT if on else DIVIDER)
    elif resource_id in (127, 128):
        with Image.open(ART / "boot.png") as source:
            logo = source.convert("RGBA")
        logo.thumbnail((164, 58), Image.Resampling.LANCZOS)
        out.paste(logo, ((size[0] - logo.width) // 2, (size[1] - logo.height) // 2), logo)
    elif resource_id == 131:
        panel(draw, (20, 38, 298, 230))
        for y in (80, 118, 157, 195):
            draw.line((43, y, 278, y), fill=DIVIDER)
    elif resource_id in (134, 152):
        for y in (111, 165):
            draw.line((0, y, 240, y), fill=DIVIDER, width=2)
        label(draw, (120, 138), "–    –" if resource_id == 134 else ":", 20)
        draw.rectangle((0, 280, 239, 319), fill=SURFACE)
    elif 135 <= resource_id <= 140:
        draw.line((22, 17, 81, 17), fill=TEXT, width=3)
        draw.line((22, 149, 81, 149), fill=TEXT, width=3)
        draw.line((24, 17, 24, 39, 48, 82, 24, 125, 24, 149), fill=TEXT, width=2)
        draw.line((79, 17, 79, 39, 55, 82, 79, 125, 79, 149), fill=TEXT, width=2)
        step = resource_id - 135
        draw.polygon((27 + step * 4, 42 + step * 7, 76 - step * 4, 42 + step * 7, 51, 78),
                     fill=ACCENT)
        if step:
            draw.polygon((51, 142 - step * 7, 30, 143, 74, 143), fill=ACCENT)
    elif resource_id == 164:
        out = Image.new("RGB", size, BACKGROUND)
        draw = ImageDraw.Draw(out)
        label(draw, (size[0] // 2, size[1] // 2 - 14), "Connected", 25)
        label(draw, (size[0] // 2, size[1] // 2 + 20), "Charging", 16, ACCENT)
    elif resource_id == 165:
        draw.rounded_rectangle((76, 106, 141, 166), radius=12, outline=ACCENT, width=3)
        draw.line((141, 129, 162, 118, 162, 154, 141, 143), fill=ACCENT, width=3)
    return out


def stock_font(old):
    # The stock renderer indexes from 8 and reads width, height and offset.
    # Its bitmaps are MSB-first. Retain stock advances and line height.
    characters = " !\x00',-./0123456789:?ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
    count, = struct.unpack_from("<I", old)
    if (count, len(characters)) != (943, 72):
        raise ValueError("Unexpected Denver menu font table")
    entries = [struct.unpack_from("<HHI", old, 8 + index * 8) for index in range(count)]
    output = bytearray(old)
    font = ImageFont.truetype(FONT, 19)
    for index, char in enumerate(characters):
        if char in (" ", "\x00"):
            continue
        width, height, offset = entries[index]
        length = (width + 7) // 8 * height
        if height != 32 or offset < 8 + count * 8 or offset + length > len(old):
            raise ValueError(f"Invalid menu glyph slot for {char}")
        if any(offset < other + (w + 7) // 8 * h and other < offset + length
               for j, (w, h, other) in enumerate(entries) if j != index):
            raise ValueError(f"Overlapping menu glyph slot for {char}")
        left, top, right, bottom = font.getbbox(char, anchor="ls")
        glyph = Image.new("L", (right - left, bottom - top))
        ImageDraw.Draw(glyph).text((-left, -top), char, anchor="ls", fill=255, font=font)
        if glyph.width > width:
            glyph = glyph.resize((width, glyph.height), Image.Resampling.LANCZOS)
        cell = Image.new("L", (width, height))
        cell.paste(glyph, ((width - glyph.width) // 2, 20 + top))
        bitmap = cell.point(lambda level: 255 if level >= 105 else 0, mode="1").tobytes()
        if len(bitmap) != length or not any(bitmap):
            raise ValueError(f"Invalid replacement glyph for {char}")
        output[offset:offset + length] = bitmap
    return output


def hide_vocabulary_label(old):
    output = bytearray(old)
    magic, version, languages = struct.unpack_from("<HBB", old)
    if (magic, version, languages) != (0x584D, 0, 20):
        raise ValueError("Unexpected Denver translation table")
    # Launcher slot 11 uses string ID 0xe6. Stock adds one for the locale header.
    for language in range(languages):
        tag, offset = struct.unpack_from("<II", old, 8 + language * 8)
        row = offset + (0xe6 + 1) * 8
        width, height, count, glyphs = struct.unpack_from("<HHHH", old, row)
        if tag != 0xe800 + language or height != 32 or not count or offset + glyphs + 2 * count > len(old):
            raise ValueError("Unexpected Denver vocabulary label")
        # The locale header has a zero word at offset 4. Glyph zero is
        # a space, so this avoids changing any shared glyph data.
        if struct.unpack_from("<H", old, offset + 4)[0] != 0:
            raise ValueError("Unexpected Denver locale header")
        struct.pack_into("<HHHH", output, row, 5, height, 1, 4)
    return output


def settings_palette(old):
    """Recolor the stock indexed widgets used by the Settings lists."""
    if len(old) != 256 * 4:
        raise ValueError("Unexpected Denver UI palette size")
    output = bytearray(old)
    # Stock Settings initializes its background and list controls with
    # these colors. Both stock palettes use identical entries here.
    for index, original, replacement in (
        (244, 0x014b, "#123a52"),
        (245, 0x041c, "#075985"),
        (246, 0x73ae, BACKGROUND),
        (247, 0xed62, "#123a52"),  # Selection background behind white text.
    ):
        offset = index * 4
        if struct.unpack_from("<HBB", old, offset) != (original, 31, 0):
            raise ValueError(f"Unexpected Denver palette entry {index}")
        red, green, blue = bytes.fromhex(replacement[1:])
        rgb565 = ((red >> 3) << 11) | ((green >> 2) << 5) | (blue >> 3)
        struct.pack_into("<H", output, offset, rgb565)
    return output


def generate(archive_path, preview_path):
    stock = STOCK.read_bytes()
    if sha256(stock).hexdigest() != STOCK_HASH:
        raise ValueError("Expected the fingerprinted Denver stock ROM")
    ids = (1, *range(2, 13), *range(15, 26), 32, 33, 34, 35, 42, 46, 50,
           *range(75, 113), *range(125, 132), *range(133, 153), 164, 165)
    previews = {}
    with ZipFile(archive_path, "w") as archive:
        for resource_id in ids:
            offset, capacity = resource_slot(stock, resource_id)
            original = stock[offset:offset + capacity]
            if resource_id in (125, 126):
                payload = settings_palette(original)
            elif resource_id == 129:
                payload = stock_font(original)
            elif resource_id == 130:
                payload = hide_vocabulary_label(original)
            else:
                with Image.open(BytesIO(original)) as source:
                    art = scene(resource_id, source.size)
                    encoded = BytesIO()
                    if source.format == "JPEG":
                        for quality in (84, 75, 65, 55, 45, 35, 25):
                            encoded = BytesIO()
                            art.save(encoded, format="JPEG", quality=quality, subsampling=2)
                            if encoded.tell() <= capacity:
                                break
                    elif source.format == "BMP":
                        art.save(encoded, format="BMP")
                    else:
                        raise ValueError(f"Unexpected format for {resource_id}")
                    payload = encoded.getvalue()
                    if source.format == "BMP":
                        payload = payload.ljust(capacity, b"\0")
                    previews[resource_id] = art
            if len(payload) > capacity:
                raise ValueError(f"Theme resource {resource_id} exceeds its {capacity}-byte slot")
            archive.writestr(ZipInfo(f"{resource_id:03d}.bin"), payload, compress_type=ZIP_DEFLATED)

    if preview_path:
        examples = (141, 142, 143, 144, 127, 11, 15, 112)
        preview = Image.new("RGB", (4 * 120, 2 * 160), BACKGROUND)
        for index, resource_id in enumerate(examples):
            thumbnail = previews[resource_id].resize((120, 160), Image.Resampling.LANCZOS)
            preview.paste(thumbnail, (index % 4 * 120, index // 4 * 160))
        preview.save(preview_path)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=ROOT / "assets/system_theme.zip")
    parser.add_argument("--preview", type=Path)
    args = parser.parse_args()
    generate(args.output, args.preview)

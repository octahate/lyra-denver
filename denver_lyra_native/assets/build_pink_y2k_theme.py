#!/usr/bin/env python3
"""Render all 134 Light Glossy Pink Y2K ROM assets from 100% real open-licensed sources.

Zero AI generation. Uses:
- Microsoft Fluent Emoji 3D PNGs (MIT License) in y2k_sources/charms/
- Google Fonts TTFs (SIL OFL 1.1) in y2k_sources/fonts/
- Real Wikimedia Commons pink photos (CC0/CC-BY/PD) in y2k_sources/photos/
Renders with Cairo 1.18 + FreeType + FFmpeg, strictly respecting every Denver flash slot budget.
"""
import ctypes
import math
import struct
import subprocess
import tempfile
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile

ASSETS = Path(__file__).resolve().parent
SOURCES = ASSETS / "y2k_sources"
CHARMS = SOURCES / "charms"
FONTS = SOURCES / "fonts"
PHOTOS = SOURCES / "photos"
ICONS_OUT = ASSETS / "icons"
THEME_ZIP = ASSETS / "system_theme.zip"
STOCK_ROM = ASSETS.parent.parent / "denver-kmp284-flash-pass1.bin"
RESOURCE_TABLE = 0x099A00

# ---- Cairo + FreeType ctypes bindings ----
cairo = ctypes.CDLL("/opt/homebrew/lib/libcairo.dylib")
ft = ctypes.CDLL("/opt/homebrew/lib/libfreetype.dylib")

CAIRO_FORMAT_ARGB32 = 0
CAIRO_OPERATOR_CLEAR = 0
CAIRO_OPERATOR_SOURCE = 1
CAIRO_OPERATOR_OVER = 2

c_vp = ctypes.c_void_p
c_d = ctypes.c_double
c_i = ctypes.c_int

cairo.cairo_image_surface_create.argtypes = [c_i, c_i, c_i]
cairo.cairo_image_surface_create.restype = c_vp
cairo.cairo_image_surface_create_from_png.argtypes = [ctypes.c_char_p]
cairo.cairo_image_surface_create_from_png.restype = c_vp
cairo.cairo_image_surface_get_width.argtypes = [c_vp]
cairo.cairo_image_surface_get_width.restype = c_i
cairo.cairo_image_surface_get_height.argtypes = [c_vp]
cairo.cairo_image_surface_get_height.restype = c_i
cairo.cairo_image_surface_get_data.argtypes = [c_vp]
cairo.cairo_image_surface_get_data.restype = c_vp
cairo.cairo_image_surface_get_stride.argtypes = [c_vp]
cairo.cairo_image_surface_get_stride.restype = c_i
cairo.cairo_surface_flush.argtypes = [c_vp]
cairo.cairo_surface_destroy.argtypes = [c_vp]
cairo.cairo_surface_write_to_png.argtypes = [c_vp, ctypes.c_char_p]
cairo.cairo_surface_write_to_png.restype = c_i

cairo.cairo_create.argtypes = [c_vp]
cairo.cairo_create.restype = c_vp
cairo.cairo_destroy.argtypes = [c_vp]
cairo.cairo_save.argtypes = [c_vp]
cairo.cairo_restore.argtypes = [c_vp]
cairo.cairo_set_source_rgba.argtypes = [c_vp, c_d, c_d, c_d, c_d]
cairo.cairo_set_source_rgb.argtypes = [c_vp, c_d, c_d, c_d]
cairo.cairo_set_source.argtypes = [c_vp, c_vp]
cairo.cairo_set_source_surface.argtypes = [c_vp, c_vp, c_d, c_d]
cairo.cairo_set_operator.argtypes = [c_vp, c_i]
cairo.cairo_paint.argtypes = [c_vp]
cairo.cairo_paint_with_alpha.argtypes = [c_vp, c_d]
cairo.cairo_mask_surface.argtypes = [c_vp, c_vp, c_d, c_d]
cairo.cairo_surface_mark_dirty.argtypes = [c_vp]
cairo.cairo_rectangle.argtypes = [c_vp, c_d, c_d, c_d, c_d]
cairo.cairo_arc.argtypes = [c_vp, c_d, c_d, c_d, c_d, c_d]
cairo.cairo_move_to.argtypes = [c_vp, c_d, c_d]
cairo.cairo_line_to.argtypes = [c_vp, c_d, c_d]
cairo.cairo_curve_to.argtypes = [c_vp, c_d, c_d, c_d, c_d, c_d, c_d]
cairo.cairo_close_path.argtypes = [c_vp]
cairo.cairo_new_path.argtypes = [c_vp]
cairo.cairo_fill.argtypes = [c_vp]
cairo.cairo_fill_preserve.argtypes = [c_vp]
cairo.cairo_stroke.argtypes = [c_vp]
cairo.cairo_stroke_preserve.argtypes = [c_vp]
cairo.cairo_clip.argtypes = [c_vp]
cairo.cairo_clip_preserve.argtypes = [c_vp]
cairo.cairo_set_line_width.argtypes = [c_vp, c_d]
cairo.cairo_translate.argtypes = [c_vp, c_d, c_d]
cairo.cairo_scale.argtypes = [c_vp, c_d, c_d]
cairo.cairo_rotate.argtypes = [c_vp, c_d]

cairo.cairo_pattern_create_linear.argtypes = [c_d, c_d, c_d, c_d]
cairo.cairo_pattern_create_linear.restype = c_vp
cairo.cairo_pattern_create_radial.argtypes = [c_d, c_d, c_d, c_d, c_d, c_d]
cairo.cairo_pattern_create_radial.restype = c_vp
cairo.cairo_pattern_add_color_stop_rgba.argtypes = [c_vp, c_d, c_d, c_d, c_d, c_d]
cairo.cairo_pattern_destroy.argtypes = [c_vp]

cairo.cairo_ft_font_face_create_for_ft_face.argtypes = [c_vp, c_i]
cairo.cairo_ft_font_face_create_for_ft_face.restype = c_vp
cairo.cairo_set_font_face.argtypes = [c_vp, c_vp]
cairo.cairo_set_font_size.argtypes = [c_vp, c_d]
cairo.cairo_show_text.argtypes = [c_vp, ctypes.c_char_p]

class TextExtents(ctypes.Structure):
    _fields_ = [("x_bearing", c_d), ("y_bearing", c_d), ("width", c_d),
                ("height", c_d), ("x_advance", c_d), ("y_advance", c_d)]

cairo.cairo_text_extents.argtypes = [c_vp, ctypes.c_char_p, ctypes.POINTER(TextExtents)]

ft.FT_Init_FreeType.argtypes = [ctypes.POINTER(c_vp)]
ft.FT_New_Face.argtypes = [c_vp, ctypes.c_char_p, ctypes.c_long, ctypes.POINTER(c_vp)]

ft_lib = c_vp()
assert ft.FT_Init_FreeType(ctypes.byref(ft_lib)) == 0
FONT_FACES = {}

def get_font(name: str):
    if name not in FONT_FACES:
        face = c_vp()
        path = str(FONTS / name).encode()
        assert ft.FT_New_Face(ft_lib, path, 0, ctypes.byref(face)) == 0, f"Font load failed: {name}"
        cf = cairo.cairo_ft_font_face_create_for_ft_face(face, 0)
        FONT_FACES[name] = (face, cf)
    return FONT_FACES[name][1]

CHARM_CACHE = {}

def get_charm(name: str):
    if name not in CHARM_CACHE:
        p = CHARMS / f"{name}.png"
        surf = cairo.cairo_image_surface_create_from_png(str(p).encode())
        w = cairo.cairo_image_surface_get_width(surf)
        h = cairo.cairo_image_surface_get_height(surf)
        assert w > 0 and h > 0, f"Bad charm PNG: {p}"
        CHARM_CACHE[name] = (surf, w, h)
    return CHARM_CACHE[name]


def hex_rgba(h: str, a: float = 1.0):
    h = h.lstrip("#")
    return (int(h[0:2], 16) / 255.0, int(h[2:4], 16) / 255.0, int(h[4:6], 16) / 255.0, a)


def rounded_rect(cr, x, y, w, h, r):
    r = min(r, w / 2.0, h / 2.0)
    cairo.cairo_new_path(cr)
    cairo.cairo_arc(cr, x + w - r, y + r, r, -math.pi / 2, 0)
    cairo.cairo_arc(cr, x + w - r, y + h - r, r, 0, math.pi / 2)
    cairo.cairo_arc(cr, x + r, y + h - r, r, math.pi / 2, math.pi)
    cairo.cairo_arc(cr, x + r, y + r, r, math.pi, 3 * math.pi / 2)
    cairo.cairo_close_path(cr)


def linear_grad(cr, x0, y0, x1, y1, stops):
    pat = cairo.cairo_pattern_create_linear(x0, y0, x1, y1)
    for pos, col, alpha in stops:
        r, g, b, _ = hex_rgba(col)
        cairo.cairo_pattern_add_color_stop_rgba(pat, pos, r, g, b, alpha)
    cairo.cairo_set_source(cr, pat)
    return pat


def radial_grad(cr, x0, y0, r0, x1, y1, r1, stops):
    pat = cairo.cairo_pattern_create_radial(x0, y0, r0, x1, y1, r1)
    for pos, col, alpha in stops:
        r, g, b, _ = hex_rgba(col)
        cairo.cairo_pattern_add_color_stop_rgba(pat, pos, r, g, b, alpha)
    cairo.cairo_set_source(cr, pat)
    return pat


def draw_charm(cr, name: str, cx: float, cy: float, size: float, alpha: float = 1.0, rot_deg: float = 0.0, shadow: bool = True):
    surf, sw, sh = get_charm(name)
    sc = size / max(sw, sh)
    dw, dh = sw * sc, sh * sc
    if shadow:
        cairo.cairo_save(cr)
        pat = radial_grad(cr, cx, cy + dh * 0.44, 0, cx, cy + dh * 0.44, dw * 0.42, [
            (0.0, "#A0336E", 0.24 * alpha),
            (1.0, "#A0336E", 0.0),
        ])
        cairo.cairo_arc(cr, cx, cy + dh * 0.44, dw * 0.42, 0, 2 * math.pi)
        cairo.cairo_fill(cr)
        cairo.cairo_pattern_destroy(pat)
        cairo.cairo_restore(cr)
    cairo.cairo_save(cr)
    cairo.cairo_translate(cr, cx, cy)
    if rot_deg:
        cairo.cairo_rotate(cr, rot_deg * math.pi / 180.0)
    cairo.cairo_scale(cr, sc, sc)
    cairo.cairo_set_source_surface(cr, surf, -sw / 2.0, -sh / 2.0)
    if alpha < 0.999:
        cairo.cairo_paint_with_alpha(cr, alpha)
    else:
        cairo.cairo_paint(cr)
    cairo.cairo_restore(cr)


def draw_charm_sticker(cr, name: str, cx: float, cy: float, max_dim: float,
                       rot_deg: float = 0.0, border_px: float = 4.0,
                       border_col: str = "#FFFFFF"):
    """Draw a 2000s Purikura-style die-cut white/pastel-rimmed charm sticker (zero dark halo on chroma cutouts)."""
    surf, sw, sh = get_charm(name)
    sc = max_dim / max(sw, sh)
    br, bg, bb, _ = hex_rgba(border_col)
    cairo.cairo_save(cr)
    cairo.cairo_translate(cr, cx, cy)
    if rot_deg:
        cairo.cairo_rotate(cr, rot_deg * math.pi / 180.0)
    # Stamp 16-angle die-cut rim around the charm's alpha silhouette
    cairo.cairo_set_source_rgba(cr, br, bg, bb, 1.0)
    steps = 16
    for k in range(steps):
        ang = 2.0 * math.pi * k / steps
        ox = math.cos(ang) * border_px
        oy = math.sin(ang) * border_px
        cairo.cairo_save(cr)
        cairo.cairo_translate(cr, ox, oy)
        cairo.cairo_scale(cr, sc, sc)
        cairo.cairo_mask_surface(cr, surf, -sw / 2.0, -sh / 2.0)
        cairo.cairo_restore(cr)
    # Draw crisp charm on top
    cairo.cairo_scale(cr, sc, sc)
    cairo.cairo_set_source_surface(cr, surf, -sw / 2.0, -sh / 2.0)
    cairo.cairo_paint(cr)
    cairo.cairo_restore(cr)


def draw_text_centered(cr, text: str, cx: float, cy: float, size: float, color: str,
                       font_name: str = "Audiowide-Regular.ttf", alpha: float = 1.0,
                       shadow_col: str | None = "#FFFFFF", shadow_dy: float = 1.5):
    cairo.cairo_set_font_face(cr, get_font(font_name))
    cairo.cairo_set_font_size(cr, size)
    ext = TextExtents()
    raw = text.encode("utf-8")
    cairo.cairo_text_extents(cr, raw, ctypes.byref(ext))
    x = cx - ext.width / 2.0 - ext.x_bearing
    y = cy - ext.height / 2.0 - ext.y_bearing
    if shadow_col:
        r, g, b, _ = hex_rgba(shadow_col)
        cairo.cairo_set_source_rgba(cr, r, g, b, 0.7 * alpha)
        cairo.cairo_move_to(cr, x, y + shadow_dy)
        cairo.cairo_show_text(cr, raw)
    r, g, b, _ = hex_rgba(color)
    cairo.cairo_set_source_rgba(cr, r, g, b, alpha)
    cairo.cairo_move_to(cr, x, y)
    cairo.cairo_show_text(cr, raw)


def draw_glossy_pink_bg(cr, w: int, h: int, grid: bool = True, sparkles: bool = True):
    # Luminous pearl-blush -> cotton-candy pink gradient
    pat = linear_grad(cr, 0, 0, w * 0.3, h, [
        (0.0, "#FFF6FA", 1.0),
        (0.45, "#FFE0F0", 1.0),
        (1.0, "#FFC2E2", 1.0),
    ])
    cairo.cairo_rectangle(cr, 0, 0, w, h)
    cairo.cairo_fill(cr)
    cairo.cairo_pattern_destroy(pat)

    # Soft iridescent radial bloom top-left & bottom-right
    for bx, by, br, col, a in [
        (w * 0.15, h * 0.12, w * 0.85, "#FFFFFF", 0.65),
        (w * 0.88, h * 0.85, w * 0.75, "#FF7EC3", 0.28),
        (w * 0.85, h * 0.18, w * 0.55, "#E0C3FC", 0.26),
    ]:
        p = radial_grad(cr, bx, by, 0, bx, by, br, [(0.0, col, a), (1.0, col, 0.0)])
        cairo.cairo_rectangle(cr, 0, 0, w, h)
        cairo.cairo_fill(cr)
        cairo.cairo_pattern_destroy(p)

    # Subtle Y2K cyber-pearl dot/line grid
    if grid:
        cairo.cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.42)
        cairo.cairo_set_line_width(cr, 1.0)
        step = 20
        for x in range(step, w, step):
            cairo.cairo_move_to(cr, x + 0.5, 0)
            cairo.cairo_line_to(cr, x + 0.5, h)
        for y in range(step, h, step):
            cairo.cairo_move_to(cr, 0, y + 0.5)
            cairo.cairo_line_to(cr, w, y + 0.5)
        cairo.cairo_stroke(cr)

    # Glossy top-curve pearl reflection arc (classic 2000s Frutiger/Y2K gel sheen)
    cairo.cairo_save(cr)
    cairo.cairo_new_path(cr)
    cairo.cairo_move_to(cr, 0, 0)
    cairo.cairo_line_to(cr, w, 0)
    cairo.cairo_line_to(cr, w, h * 0.22)
    cairo.cairo_curve_to(cr, w * 0.65, h * 0.34, w * 0.35, h * 0.14, 0, h * 0.28)
    cairo.cairo_close_path(cr)
    pat = linear_grad(cr, 0, 0, 0, h * 0.32, [(0.0, "#FFFFFF", 0.55), (1.0, "#FFFFFF", 0.04)])
    cairo.cairo_fill(cr)
    cairo.cairo_pattern_destroy(pat)
    cairo.cairo_restore(cr)

    if sparkles:
        for sx, sy, sr in [(w * 0.12, h * 0.09, 6), (w * 0.89, h * 0.14, 7), (w * 0.15, h * 0.88, 5), (w * 0.86, h * 0.86, 6)]:
            draw_four_point_star(cr, sx, sy, sr, "#FFFFFF", 0.85)


def draw_four_point_star(cr, cx, cy, r, color="#FFFFFF", alpha=0.9):
    cr_r, cr_g, cr_b, _ = hex_rgba(color)
    cairo.cairo_set_source_rgba(cr, cr_r, cr_g, cr_b, alpha)
    cairo.cairo_new_path(cr)
    cairo.cairo_move_to(cr, cx, cy - r)
    cairo.cairo_curve_to(cr, cx + r * 0.12, cy - r * 0.12, cx + r * 0.12, cy - r * 0.12, cx + r, cy)
    cairo.cairo_curve_to(cr, cx + r * 0.12, cy + r * 0.12, cx + r * 0.12, cy + r * 0.12, cx, cy + r)
    cairo.cairo_curve_to(cr, cx - r * 0.12, cy + r * 0.12, cx - r * 0.12, cy + r * 0.12, cx - r, cy)
    cairo.cairo_curve_to(cr, cx - r * 0.12, cy - r * 0.12, cx - r * 0.12, cy - r * 0.12, cx, cy - r)
    cairo.cairo_close_path(cr)
    cairo.cairo_fill(cr)


def draw_glossy_pill(cr, x, y, w, h, r, top_col="#FFFFFF", mid_col="#FFD8EC", bot_col="#FFA8D5",
                     border_col="#E488BA", glass_alpha=0.72, outer_shadow: bool = True):
    # Outer chrome rim shadow (disabled on binary chroma-keyed icons to prevent muddy fringe!)
    if outer_shadow:
        rounded_rect(cr, x, y + 1.5, w, h, r)
        cairo.cairo_set_source_rgba(cr, 0.72, 0.25, 0.50, 0.22)
        cairo.cairo_fill(cr)

    # Main glossy gradient body
    rounded_rect(cr, x, y, w, h, r)
    pat = linear_grad(cr, x, y, x, y + h, [
        (0.0, top_col, 1.0),
        (0.52, mid_col, 1.0),
        (1.0, bot_col, 1.0),
    ])
    cairo.cairo_fill_preserve(cr)
    cairo.cairo_pattern_destroy(pat)

    # Top-half gel highlight clipped inside pill
    cairo.cairo_save(cr)
    cairo.cairo_clip(cr)
    rounded_rect(cr, x + 2, y + 1.5, w - 4, h * 0.52, max(2.0, r - 2))
    gpat = linear_grad(cr, x, y, x, y + h * 0.52, [
        (0.0, "#FFFFFF", glass_alpha),
        (1.0, "#FFFFFF", 0.06),
    ])
    cairo.cairo_fill(cr)
    cairo.cairo_pattern_destroy(gpat)
    cairo.cairo_restore(cr)

    # Crisp chrome-pink bevel border
    rounded_rect(cr, x + 0.75, y + 0.75, w - 1.5, h - 1.5, max(1.0, r - 0.5))
    br, bg, bb, _ = hex_rgba(border_col)
    cairo.cairo_set_source_rgba(cr, br, bg, bb, 0.92)
    cairo.cairo_set_line_width(cr, 1.5)
    cairo.cairo_stroke(cr)

    # Inner specular white rim
    rounded_rect(cr, x + 2.0, y + 2.0, w - 4.0, h - 4.0, max(1.0, r - 1.8))
    cairo.cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.78)
    cairo.cairo_set_line_width(cr, 1.0)
    cairo.cairo_stroke(cr)


def surface_to_bmp_bytes(surf, target_w: int, target_h: int) -> bytes:
    """Convert Cairo ARGB32 surface to 24-bit bottom-up Windows BMP (downsampling via ffmpeg if larger)."""
    cairo.cairo_surface_flush(surf)
    sw = cairo.cairo_image_surface_get_width(surf)
    sh = cairo.cairo_image_surface_get_height(surf)
    with tempfile.NamedTemporaryFile(suffix=".png", delete=False) as tf:
        tmp_png = Path(tf.name)
    try:
        cairo.cairo_surface_write_to_png(surf, str(tmp_png).encode())
        vf = f"scale={target_w}:{target_h}:flags=lanczos" if (sw != target_w or sh != target_h) else "null"
        rgb = subprocess.check_output([
            "ffmpeg", "-v", "error", "-i", str(tmp_png),
            "-vf", vf, "-f", "rawvideo", "-pix_fmt", "rgb24", "-"
        ])
    finally:
        tmp_png.unlink(missing_ok=True)
    return rgb_to_bmp24(rgb, target_w, target_h)


def rgb_to_bmp24(rgb: bytes, w: int, h: int) -> bytes:
    row_bytes = w * 3
    pad = (4 - (row_bytes % 4)) % 4
    stride = row_bytes + pad
    body_sz = stride * h
    file_sz = 54 + body_sz
    hdr = bytearray(54)
    hdr[0:2] = b"BM"
    struct.pack_into("<IHHI", hdr, 2, file_sz, 0, 0, 54)
    struct.pack_into("<IIIHHIIIIII", hdr, 14, 40, w, h, 1, 24, 0, body_sz, 2835, 2835, 0, 0)
    body = bytearray(body_sz)
    for y in range(h):
        src_y = h - 1 - y
        src_off = src_y * w * 3
        dst_off = y * stride
        for x in range(w):
            so = src_off + x * 3
            do = dst_off + x * 3
            body[do] = rgb[so + 2]
            body[do + 1] = rgb[so + 1]
            body[do + 2] = rgb[so]
    return bytes(hdr) + bytes(body)


def surface_to_chroma_bmp_bytes(surf, w: int, h: int,
                                key: tuple[int, int, int] = (140, 140, 140),
                                bg_blend: tuple[int, int, int] = (255, 217, 236)) -> bytes:
    """Convert transparent Cairo ARGB32 surface to 24-bit BMP with crisp binary chroma-key edges.

    Pixels with alpha < 128 become exact chroma-key (#8C8C8C) so zero grey AA fringe leaks onto the screen.
    Pixels with alpha >= 128 are composited over bg_blend (light pink wallpaper tone) instead of #8C8C8C grey.
    """
    cairo.cairo_surface_flush(surf)
    sw = cairo.cairo_image_surface_get_width(surf)
    sh = cairo.cairo_image_surface_get_height(surf)
    assert sw == w and sh == h
    stride = cairo.cairo_image_surface_get_stride(surf)
    ptr = cairo.cairo_image_surface_get_data(surf)
    raw = ctypes.string_at(ptr, stride * h)
    kr, kg, kb = key
    br, bg, bb = bg_blend
    rgb = bytearray(w * h * 3)
    for y in range(h):
        row = y * stride
        dst_row = y * w * 3
        for x in range(w):
            o = row + x * 4
            b_pm = raw[o]
            g_pm = raw[o + 1]
            r_pm = raw[o + 2]
            a = raw[o + 3]
            do = dst_row + x * 3
            if a < 128:
                rgb[do] = kr
                rgb[do + 1] = kg
                rgb[do + 2] = kb
            else:
                inv = 255 - a
                r = r_pm + ((inv * br + 127) // 255)
                g = g_pm + ((inv * bg + 127) // 255)
                b = b_pm + ((inv * bb + 127) // 255)
                if r > 255: r = 255
                if g > 255: g = 255
                if b > 255: b = 255
                if r == kr and g == kg and b == kb:
                    r = min(255, r + 1)
                rgb[do] = r
                rgb[do + 1] = g
                rgb[do + 2] = b
    return rgb_to_bmp24(bytes(rgb), w, h)


def surface_to_camera_jpeg_fit(surf, max_bytes: int,
                               bg_blend: tuple[int, int, int] = (255, 240, 248)) -> bytes:
    """Snap transparent camera-cutout pixels cleanly to pure #000000 and encode at max JPEG quality (q=1 first)."""
    cairo.cairo_surface_flush(surf)
    w = cairo.cairo_image_surface_get_width(surf)
    h = cairo.cairo_image_surface_get_height(surf)
    stride = cairo.cairo_image_surface_get_stride(surf)
    ptr = cairo.cairo_image_surface_get_data(surf)
    buf = (ctypes.c_ubyte * (stride * h)).from_address(ptr)
    br, bg, bb = bg_blend
    for y in range(h):
        row = y * stride
        for x in range(w):
            o = row + x * 4
            a = buf[o + 3]
            if a < 140:
                buf[o] = 0
                buf[o + 1] = 0
                buf[o + 2] = 0
                buf[o + 3] = 255
            else:
                inv = 255 - a
                b = min(255, buf[o] + ((inv * bb + 127) // 255))
                g = min(255, buf[o + 1] + ((inv * bg + 127) // 255))
                r = min(255, buf[o + 2] + ((inv * br + 127) // 255))
                # Keep opaque pixels safely above black chroma-key threshold (Y > ~24)
                if r < 32 and g < 32 and b < 32:
                    r, g, b = 40, 28, 36
                buf[o] = b
                buf[o + 1] = g
                buf[o + 2] = r
                buf[o + 3] = 255
    cairo.cairo_surface_mark_dirty(surf)
    with tempfile.NamedTemporaryFile(suffix=".png", delete=False) as tf:
        tmp_png = Path(tf.name)
    try:
        cairo.cairo_surface_write_to_png(surf, str(tmp_png).encode())
        best = None
        for q in (1, 2, 3, 4, 5, 6, 8, 10, 12, 16, 20):
            data = subprocess.check_output([
                "ffmpeg", "-v", "error", "-i", str(tmp_png),
                "-pix_fmt", "yuvj420p", "-q:v", str(q),
                "-huffman", "optimal", "-f", "mjpeg", "-"
            ])
            eoi = data.rfind(b"\xff\xd9")
            if eoi != -1:
                data = data[: eoi + 2]
            best = data
            if len(data) <= max_bytes and data.startswith(b"\xff\xd8") and data.endswith(b"\xff\xd9"):
                return data
        raise ValueError(f"Could not fit camera frame into {max_bytes} B (smallest {len(best)} B)")
    finally:
        tmp_png.unlink(missing_ok=True)


def surface_to_jpeg_fit(surf, max_bytes: int, target_w: int | None = None, target_h: int | None = None) -> bytes:
    """Encode Cairo surface as baseline JPEG strictly <= max_bytes."""
    cairo.cairo_surface_flush(surf)
    with tempfile.NamedTemporaryFile(suffix=".png", delete=False) as tf:
        tmp_png = Path(tf.name)
    try:
        cairo.cairo_surface_write_to_png(surf, str(tmp_png).encode())
        return file_to_jpeg_fit(tmp_png, max_bytes, target_w, target_h)
    finally:
        tmp_png.unlink(missing_ok=True)


def file_to_jpeg_fit(img_path: Path, max_bytes: int, target_w: int | None = None, target_h: int | None = None) -> bytes:
    vf = f"scale={target_w}:{target_h}:flags=lanczos" if (target_w and target_h) else "null"
    best = None
    for q in (2, 3, 4, 5, 6, 8, 10, 12, 15, 18, 22, 26, 30):
        data = subprocess.check_output([
            "ffmpeg", "-v", "error", "-i", str(img_path),
            "-vf", vf, "-pix_fmt", "yuvj420p", "-q:v", str(q),
            "-huffman", "optimal", "-f", "mjpeg", "-"
        ])
        # Ensure clean EOI
        eoi = data.rfind(b"\xff\xd9")
        if eoi != -1:
            data = data[: eoi + 2]
        best = data
        if len(data) <= max_bytes and data.startswith(b"\xff\xd8") and data.endswith(b"\xff\xd9"):
            return data
    raise ValueError(f"Could not fit {img_path} into {max_bytes} B (smallest {len(best)} B)")


def make_canvas(w: int, h: int):
    surf = cairo.cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h)
    cr = cairo.cairo_create(surf)
    return surf, cr


def stock_slot_capacity(stock: bytes, res_id: int) -> int:
    _, size = struct.unpack_from("<II", stock, RESOURCE_TABLE + res_id * 8)
    return size


# ---- 1. Render 2000s Glossy Charm Icons (BMPs) ----
def render_charm_icon_bmp(size: int, charm_name: str, hero: bool = False, extra_charm: str | None = None,
                          tint: tuple[str, str, str, str] | None = None) -> bytes:
    # Render onto a pure transparent RGBA canvas (alpha=0 outside the rounded card) with outer_shadow=False,
    # then snap alpha<128 to exact #8C8C8C and composite edge pixels over light pink (#FFD9EC) — zero grey halo!
    surf, cr = make_canvas(size, size)

    pad = 3 if size <= 68 else 6
    rad = 15 if size <= 68 else 26
    if tint:
        top_c, mid_c, bot_c, brd_c = tint
    elif hero:
        top_c, mid_c, bot_c, brd_c = "#FFC2E2", "#FF69B4", "#E63990", "#D1267E"
    else:
        top_c, mid_c, bot_c, brd_c = "#FFFFFF", "#FFE3F2", "#FFB5DC", "#EA9AC4"

    draw_glossy_pill(cr, pad, pad, size - pad * 2, size - pad * 2, rad,
                     top_col=top_c, mid_col=mid_c, bot_col=bot_c, border_col=brd_c,
                     glass_alpha=0.82 if not hero else 0.55, outer_shadow=False)

    charm_sz = size * (0.58 if not extra_charm else 0.55)
    draw_charm(cr, charm_name, size / 2.0, size / 2.0 + (1 if size > 68 else 0), charm_sz, shadow=True)
    if extra_charm:
        draw_charm(cr, extra_charm, size * 0.76, size * 0.25, size * 0.27, shadow=False)
    else:
        draw_four_point_star(cr, size * 0.22, size * 0.21, 3.2 if size <= 68 else 5.5, "#FFFFFF", 0.9)

    bmp = surface_to_chroma_bmp_bytes(surf, size, size)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return bmp


def render_arrow_bmp(up: bool) -> bytes:
    w, h = 32, 48
    surf, cr = make_canvas(w, h)
    draw_glossy_pill(cr, 2, 2, w - 4, h - 4, 12,
                     top_col="#FFFFFF", mid_col="#FFD8EC", bot_col="#FF9BD0", border_col="#EA9AC4",
                     outer_shadow=False)
    draw_charm(cr, "up_arrow" if up else "down_arrow", w / 2.0, h / 2.0, 22, shadow=False)
    bmp = surface_to_chroma_bmp_bytes(surf, w, h)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return bmp


# ---- 2. Render 11 ICONIC Light Glossy Pink Y2K Wallpapers (Zero AI, Real 3D Charms + 2000s Vector Art) ----
def hex_rgb(c: str):
    r, g, b, _ = hex_rgba(c)
    return r, g, b


def draw_aqua_bubble(cr, cx, cy, r, tint="#FF7AC3", alpha=0.55):
    # Translucent 2000s Frutiger / Y2K glossy glass orb
    pat = radial_grad(cr, cx - r * 0.25, cy - r * 0.28, r * 0.1, cx, cy, r, [
        (0.0, "#FFFFFF", min(1.0, alpha + 0.35)),
        (0.55, tint, alpha * 0.45),
        (0.86, tint, alpha * 0.85),
        (1.0, "#FFFFFF", alpha * 0.95),
    ])
    cairo.cairo_new_path(cr)
    cairo.cairo_arc(cr, cx, cy, r, 0, 2 * math.pi)
    cairo.cairo_fill(cr)
    cairo.cairo_pattern_destroy(pat)
    # Crisp top-left specular crescent
    cairo.cairo_save(cr)
    cairo.cairo_translate(cr, cx - r * 0.26, cy - r * 0.32)
    cairo.cairo_rotate(cr, -0.5)
    cairo.cairo_scale(cr, r * 0.38, r * 0.20)
    cairo.cairo_new_path(cr)
    cairo.cairo_arc(cr, 0, 0, 1.0, 0, 2 * math.pi)
    cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.82)
    cairo.cairo_fill(cr)
    cairo.cairo_restore(cr)


def draw_chrome_orbit(cr, cx, cy, rx, ry, angle_rad, color="#FFFFFF", alpha=0.85, lw=2.2):
    cairo.cairo_save(cr)
    cairo.cairo_translate(cr, cx, cy)
    cairo.cairo_rotate(cr, angle_rad)
    cairo.cairo_scale(cr, rx, ry)
    cairo.cairo_new_path(cr)
    cairo.cairo_arc(cr, 0, 0, 1.0, 0, 2 * math.pi)
    cairo.cairo_restore(cr)
    r, g, b = hex_rgb(color)
    cairo.cairo_set_source_rgba(cr, r, g, b, alpha)
    cairo.cairo_set_line_width(cr, lw)
    cairo.cairo_stroke(cr)


def draw_status_bar_strip(cr, w: int):
    """Sleek glossy bubblegum-pink top strip (y=0..26) so stock OS white status-bar text/clock is 100% legible."""
    pat = linear_grad(cr, 0, 0, 0, 26, [(0.0, "#F05AA6", 0.94), (1.0, "#D42A82", 0.94)])
    cairo.cairo_rectangle(cr, 0, 0, w, 26); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
    cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.55)
    cairo.cairo_rectangle(cr, 0, 25, w, 1); cairo.cairo_fill(cr)


def draw_vibrant_pink_text_bg(cr, w: int, h: int, grid: bool = True):
    """Vibrant glossy bubblegum-pink background (high contrast for stock OS WHITE text in Settings/Pickers/Submenus!)."""
    pat = linear_grad(cr, 0, 0, 0, h, [
        (0.0, "#E84B9B", 1.0),
        (0.55, "#D63386", 1.0),
        (1.0, "#B81D6B", 1.0),
    ])
    cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
    if grid:
        cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.12)
        cairo.cairo_set_line_width(cr, 1.0)
        for x in range(0, w, 20):
            cairo.cairo_move_to(cr, x + 0.5, 0); cairo.cairo_line_to(cr, x + 0.5, h)
        for y in range(0, h, 20):
            cairo.cairo_move_to(cr, 0, y + 0.5); cairo.cairo_line_to(cr, w, y + 0.5)
        cairo.cairo_stroke(cr)
    # Subtle glossy top highlight
    gpat = linear_grad(cr, 0, 0, 0, h * 0.20, [(0.0, "#FFFFFF", 0.22), (1.0, "#FFFFFF", 0.0)])
    cairo.cairo_rectangle(cr, 0, 0, w, h * 0.20); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(gpat)


def draw_gloss_sheen(cr, w, h, alpha=0.42):
    cairo.cairo_new_path(cr)
    cairo.cairo_move_to(cr, 0, 0)
    cairo.cairo_line_to(cr, w, 0)
    cairo.cairo_line_to(cr, w, h * 0.22)
    cairo.cairo_curve_to(cr, w * 0.62, h * 0.32, w * 0.32, h * 0.14, 0, h * 0.24)
    cairo.cairo_close_path(cr)
    gpat = linear_grad(cr, 0, 0, 0, h * 0.30, [(0.0, "#FFFFFF", alpha), (1.0, "#FFFFFF", 0.0)])
    cairo.cairo_fill(cr)
    cairo.cairo_pattern_destroy(gpat)


def render_iconic_y2k_wallpaper(idx: int, max_bytes: int) -> bytes:
    """11 unmistakably 2000s Light Glossy Pink Y2K wallpapers (idx 0..10 -> res_141..151)."""
    w, h = 240, 320
    surf, cr = make_canvas(w, h)

    # Soft pearl-blush base common to all (bright enough for crisp dark launcher text!)
    if idx == 0:
        # 1. Y2K Chrome Starburst & Iridescent CD-ROM
        pat = radial_grad(cr, w * 0.5, h * 0.45, 10, w * 0.5, h * 0.45, 220, [
            (0.0, "#FFFFFF", 1.0), (0.45, "#FFE3F2", 1.0), (1.0, "#FFB5DC", 1.0)
        ])
        cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
        # 2000s sunburst rays
        cx, cy = w * 0.5, h * 0.46
        for k in range(16):
            a0 = k * (2 * math.pi / 16)
            a1 = a0 + (math.pi / 16)
            cairo.cairo_new_path(cr)
            cairo.cairo_move_to(cr, cx, cy)
            cairo.cairo_line_to(cr, cx + 260 * math.cos(a0), cy + 260 * math.sin(a0))
            cairo.cairo_line_to(cr, cx + 260 * math.cos(a1), cy + 260 * math.sin(a1))
            cairo.cairo_close_path(cr)
            cairo.cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.32)
            cairo.cairo_fill(cr)
        # Chrome concentric rings & tilted orbit
        for rad in (62, 92, 122):
            draw_chrome_orbit(cr, cx, cy, rad, rad, 0, "#FFFFFF", 0.72, 1.6)
        draw_chrome_orbit(cr, cx, cy, 118, 44, -0.42, "#FF5CA8", 0.65, 2.4)
        draw_chrome_orbit(cr, cx, cy, 118, 44, -0.42, "#FFFFFF", 0.9, 1.2)
        draw_charm(cr, "cd", 46, 54, 48, shadow=True)
        draw_charm(cr, "cd", 196, 266, 52, shadow=True)
        draw_charm(cr, "sparkles", 196, 56, 36, shadow=False)
        draw_charm(cr, "star", 42, 268, 34, shadow=True)
        for sx, sy, sr in [(120, 26, 9), (26, 162, 7), (214, 152, 8), (120, 294, 9)]:
            draw_four_point_star(cr, sx, sy, sr, "#FFFFFF", 0.95)

    elif idx == 1:
        # 2. 2000s Frutiger / Glossy Aqua Bubbles & Floating Hearts
        pat = linear_grad(cr, 0, 0, w, h, [
            (0.0, "#FFF5FA", 1.0), (0.5, "#FFD8EE", 1.0), (1.0, "#FFB0DA", 1.0)
        ])
        cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
        # Soft glossy diagonal ribbon
        cairo.cairo_new_path(cr)
        cairo.cairo_move_to(cr, -10, 210)
        cairo.cairo_curve_to(cr, 70, 130, 170, 250, 250, 120)
        cairo.cairo_line_to(cr, 250, 185)
        cairo.cairo_curve_to(cr, 170, 300, 70, 190, -10, 265)
        cairo.cairo_close_path(cr)
        rpat = linear_grad(cr, 0, 120, w, 280, [(0.0, "#FFFFFF", 0.55), (0.5, "#FF85C4", 0.30), (1.0, "#FFFFFF", 0.55)])
        cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(rpat)
        # Glossy Aqua glass spheres
        for bx, by, br, col in [
            (40, 56, 32, "#FF69B4"), (204, 72, 26, "#FF99D6"), (26, 240, 28, "#FF85C4"),
            (196, 256, 36, "#FF5CA8"), (120, 34, 16, "#FFAAD8"), (152, 290, 18, "#FF80C0"),
            (64, 286, 14, "#FFFFFF"), (180, 140, 15, "#FF99D6"),
        ]:
            draw_aqua_bubble(cr, bx, by, br, col, 0.58)
        draw_charm(cr, "sparkling_heart", 46, 56, 34, shadow=True)
        draw_charm(cr, "pink_heart", 196, 254, 38, shadow=True)
        draw_charm(cr, "sparkles", 200, 58, 28, shadow=False)
        for sx, sy, sr in [(88, 38, 7), (28, 156, 6), (212, 188, 8), (112, 294, 7)]:
            draw_four_point_star(cr, sx, sy, sr, "#FFFFFF", 0.92)

    elif idx == 2:
        # 3. Strawberry-Milk Y2K Gingham Plaid & Butterflies
        cairo.cairo_set_source_rgb(cr, *hex_rgb("#FFF6FA"))
        cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr)
        # Crisp gingham vertical & horizontal bands
        step = 24
        for x in range(0, w, step * 2):
            cairo.cairo_set_source_rgba(cr, 1.0, 0.72, 0.87, 0.38)
            cairo.cairo_rectangle(cr, x, 0, step, h); cairo.cairo_fill(cr)
        for y in range(0, h, step * 2):
            cairo.cairo_set_source_rgba(cr, 1.0, 0.65, 0.84, 0.34)
            cairo.cairo_rectangle(cr, 0, y, w, step); cairo.cairo_fill(cr)
        # Soft bright center halo so launcher text pops
        cpat = radial_grad(cr, w * 0.5, h * 0.5, 16, w * 0.5, h * 0.5, 130, [
            (0.0, "#FFFFFF", 0.68), (1.0, "#FFFFFF", 0.0)
        ])
        cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(cpat)
        # Pearl lace inner border
        rounded_rect(cr, 10, 10, w - 20, h - 20, 18)
        cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.85)
        cairo.cairo_set_line_width(cr, 2.5); cairo.cairo_stroke(cr)
        draw_charm(cr, "butterfly", 44, 48, 44, shadow=True)
        draw_charm(cr, "butterfly", 196, 268, 46, shadow=True)
        draw_charm(cr, "sparkles", 198, 48, 30, shadow=False)
        draw_charm(cr, "pink_heart", 44, 272, 30, shadow=True)

    elif idx == 3:
        # 4. Harajuku Candy Stripes, Sakura & Glossy Pink Ribbons
        pat = linear_grad(cr, 0, 0, 0, h, [(0.0, "#FFF7FB", 1.0), (1.0, "#FFD4EB", 1.0)])
        cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
        # Diagonal pastel candy stripes
        cairo.cairo_save(cr)
        cairo.cairo_translate(cr, w / 2.0, h / 2.0)
        cairo.cairo_rotate(cr, -0.52)
        for sx in range(-320, 320, 32):
            cairo.cairo_set_source_rgba(cr, 1.0, 0.70, 0.86, 0.34)
            cairo.cairo_rectangle(cr, sx, -300, 15, 600); cairo.cairo_fill(cr)
        cairo.cairo_restore(cr)
        # Scalloped pearl lace trim top & bottom
        for x in range(12, w, 24):
            cairo.cairo_new_path(cr); cairo.cairo_arc(cr, x, 10, 12, 0, math.pi)
            cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.85); cairo.cairo_fill(cr)
            cairo.cairo_new_path(cr); cairo.cairo_arc(cr, x, h - 10, 12, math.pi, 2 * math.pi)
            cairo.cairo_fill(cr)
        draw_charm(cr, "ribbon", 120, 34, 44, shadow=True)
        draw_charm(cr, "cherry_blossom", 40, 44, 34, shadow=True)
        draw_charm(cr, "cherry_blossom", 200, 44, 34, shadow=True)
        draw_charm(cr, "heart_ribbon", 120, 282, 42, shadow=True)
        draw_charm(cr, "cherry_blossom", 42, 278, 32, shadow=True)
        draw_charm(cr, "cherry_blossom", 198, 278, 32, shadow=True)

    elif idx == 4:
        # 5. Y2K Cyber Wireframe Globe & Chrome Orbits (2000s Tech Aesthetic!)
        pat = linear_grad(cr, 0, 0, 0, h, [(0.0, "#FFEBF5", 1.0), (0.5, "#FFF6FA", 1.0), (1.0, "#FFC2E3", 1.0)])
        cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
        # Subtle cyber dot-matrix
        cairo.cairo_set_source_rgba(cr, 0.90, 0.42, 0.68, 0.22)
        for x in range(12, w, 18):
            for y in range(12, h, 18):
                cairo.cairo_new_path(cr); cairo.cairo_arc(cr, x, y, 1.3, 0, 2 * math.pi); cairo.cairo_fill(cr)
        # Classic Y2K wireframe globe in center
        cx, cy, R = w * 0.5, h * 0.48, 86.0
        gpat = radial_grad(cr, cx - 22, cy - 22, 8, cx, cy, R, [
            (0.0, "#FFFFFF", 0.78), (0.7, "#FFB8DE", 0.28), (1.0, "#FF69B4", 0.45)
        ])
        cairo.cairo_new_path(cr); cairo.cairo_arc(cr, cx, cy, R, 0, 2 * math.pi); cairo.cairo_fill(cr)
        cairo.cairo_pattern_destroy(gpat)
        # Latitudes & longitudes
        for frac in (0.28, 0.58, 0.84, 1.0):
            draw_chrome_orbit(cr, cx, cy, R * frac, R, 0, "#FFFFFF", 0.85, 1.4)
        for dy in (-54, -26, 0, 26, 54):
            rx = math.sqrt(max(1.0, R * R - dy * dy))
            draw_chrome_orbit(cr, cx, cy + dy, rx, rx * 0.22, 0, "#FF6BB5", 0.55, 1.3)
        # Tilted chrome planetary rings
        draw_chrome_orbit(cr, cx, cy, 124, 34, -0.38, "#FF4FA3", 0.78, 3.0)
        draw_chrome_orbit(cr, cx, cy, 124, 34, -0.38, "#FFFFFF", 0.95, 1.3)
        draw_chrome_orbit(cr, cx, cy, 118, 28, 0.48, "#FFFFFF", 0.82, 1.8)
        draw_charm(cr, "crystal_ball", 42, 48, 42, shadow=True)
        draw_charm(cr, "sparkles", 198, 48, 34, shadow=False)
        draw_charm(cr, "star", 196, 272, 34, shadow=True)
        for sx, sy, sr in [(120, 24, 9), (26, 274, 8), (212, 152, 7)]:
            draw_four_point_star(cr, sx, sy, sr, "#FFFFFF", 0.95)

    elif idx == 5:
        # 6. McBling Quilted Pearl-Pink Diamond & Princess Crown
        pat = linear_grad(cr, 0, 0, 0, h, [(0.0, "#FFF2F8", 1.0), (1.0, "#FFC4E4", 1.0)])
        cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
        # Quilted diagonal stitch lines
        step = 34
        cairo.cairo_set_line_width(cr, 1.4)
        for k in range(-12, 20):
            x0 = k * step
            cairo.cairo_set_source_rgba(cr, 0.92, 0.45, 0.70, 0.34)
            cairo.cairo_move_to(cr, x0, 0); cairo.cairo_line_to(cr, x0 + h, h); cairo.cairo_stroke(cr)
            cairo.cairo_move_to(cr, x0 + h, 0); cairo.cairo_line_to(cr, x0, h); cairo.cairo_stroke(cr)
            cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.65)
            cairo.cairo_move_to(cr, x0 + 1.5, 0); cairo.cairo_line_to(cr, x0 + h + 1.5, h); cairo.cairo_stroke(cr)
        # Pearl studs at diamond intersections
        for row in range(0, h + step, step // 2):
            off = (step // 2) if ((row // (step // 2)) % 2) else 0
            for col in range(off, w + step, step):
                cairo.cairo_new_path(cr); cairo.cairo_arc(cr, col, row, 2.8, 0, 2 * math.pi)
                cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.92); cairo.cairo_fill(cr)
                cairo.cairo_new_path(cr); cairo.cairo_arc(cr, col, row, 2.8, 0, 2 * math.pi)
                cairo.cairo_set_source_rgba(cr, 0.90, 0.48, 0.72, 0.45)
                cairo.cairo_set_line_width(cr, 0.7); cairo.cairo_stroke(cr)
        draw_charm(cr, "crown", 120, 38, 46, shadow=True)
        draw_charm(cr, "gem", 42, 46, 30, shadow=True)
        draw_charm(cr, "gem", 198, 46, 30, shadow=True)
        draw_charm(cr, "heart_ribbon", 120, 280, 44, shadow=True)
        draw_charm(cr, "sparkles", 42, 276, 28, shadow=False)
        draw_charm(cr, "sparkles", 198, 276, 28, shadow=False)

    elif idx == 6:
        # 7. 2000s Pop-Star Disco Mirror Ball & Holo Sparkle Beams
        pat = linear_grad(cr, 0, 0, w, h, [
            (0.0, "#FFF4FA", 1.0), (0.35, "#FFE0F2", 1.0), (0.7, "#F5D0FF", 1.0), (1.0, "#FFB8E0", 1.0)
        ])
        cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
        # Soft diagonal spotlight beams from top mirror ball
        for ang, bw in [(-0.55, 28), (-0.18, 34), (0.20, 32), (0.52, 28)]:
            cairo.cairo_save(cr)
            cairo.cairo_translate(cr, 120, 40)
            cairo.cairo_rotate(cr, ang)
            bpat = linear_grad(cr, 0, 0, 0, 300, [(0.0, "#FFFFFF", 0.55), (1.0, "#FFFFFF", 0.0)])
            cairo.cairo_move_to(cr, -6, 0); cairo.cairo_line_to(cr, 6, 0)
            cairo.cairo_line_to(cr, bw, 310); cairo.cairo_line_to(cr, -bw, 310); cairo.cairo_close_path(cr)
            cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(bpat)
            cairo.cairo_restore(cr)
        # Hanging string + disco mirror ball!
        cairo.cairo_set_source_rgba(cr, 0.85, 0.45, 0.68, 0.8)
        cairo.cairo_set_line_width(cr, 2.0)
        cairo.cairo_move_to(cr, 120, 0); cairo.cairo_line_to(cr, 120, 36); cairo.cairo_stroke(cr)
        draw_charm(cr, "mirror_ball", 120, 48, 52, shadow=True)
        draw_charm(cr, "sparkles", 62, 46, 30, shadow=False)
        draw_charm(cr, "sparkles", 178, 46, 30, shadow=False)
        draw_charm(cr, "gem", 44, 274, 34, shadow=True)
        draw_charm(cr, "star", 196, 274, 36, shadow=True)
        for sx, sy, sr in [(32, 136, 8), (208, 124, 9), (120, 286, 10), (74, 240, 6), (168, 232, 6)]:
            draw_four_point_star(cr, sx, sy, sr, "#FFFFFF", 0.95)

    elif idx == 7:
        # 8. Y2K Pastel Checkerboard & Walkman Audio Waves
        pat = linear_grad(cr, 0, 0, 0, h, [(0.0, "#FFF7FB", 1.0), (0.6, "#FFE3F2", 1.0), (1.0, "#FFB5DC", 1.0)])
        cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
        # Classic Y2K pink checkerboard fade at top and bottom!
        sq = 20
        for row in range(5):
            alpha = 0.46 - row * 0.08
            for col in range(w // sq + 1):
                if (row + col) % 2 == 0:
                    cairo.cairo_set_source_rgba(cr, 1.0, 0.56, 0.80, alpha)
                    cairo.cairo_rectangle(cr, col * sq, row * sq, sq, sq); cairo.cairo_fill(cr)
                    cairo.cairo_rectangle(cr, col * sq, h - (row + 1) * sq, sq, sq); cairo.cairo_fill(cr)
        # Glossy audio wave ribbons across middle
        for dy, col, a in [(-14, "#FF69B4", 0.45), (0, "#FFFFFF", 0.85), (14, "#FF99D1", 0.45)]:
            cairo.cairo_new_path(cr)
            cairo.cairo_move_to(cr, 0, 160 + dy)
            for x in range(0, w + 12, 12):
                y = 160 + dy + math.sin(x * 0.055) * 18
                cairo.cairo_line_to(cr, x, y)
            cairo.cairo_set_source_rgba(cr, *hex_rgb(col), a)
            cairo.cairo_set_line_width(cr, 5.0); cairo.cairo_stroke(cr)
        draw_charm(cr, "headphone", 48, 52, 46, shadow=True)
        draw_charm(cr, "musical_notes", 194, 52, 40, shadow=True)
        draw_charm(cr, "cd", 194, 270, 44, shadow=True)
        draw_charm(cr, "sparkles", 46, 272, 32, shadow=False)

    elif idx == 8:
        # 9. Glossy Liquid Chrome Waves (2000s iPod / Sony Walkman / Winamp Glass Era)
        pat = linear_grad(cr, 0, 0, 0, h, [(0.0, "#FFF6FA", 1.0), (0.5, "#FFDDF0", 1.0), (1.0, "#FFB0DB", 1.0)])
        cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
        # 3 layered glossy S-curve glass ribbons
        waves = [
            (72, 118, "#FF7EC3", "#FFFFFF", 0.48),
            (152, 198, "#FFFFFF", "#FF9AD0", 0.58),
            (236, 278, "#FF5CA8", "#FFE6F4", 0.44),
        ]
        for y0, y1, c1, c2, a in waves:
            cairo.cairo_new_path(cr)
            cairo.cairo_move_to(cr, 0, y0)
            cairo.cairo_curve_to(cr, 80, y0 - 44, 160, y0 + 44, w, y0 - 12)
            cairo.cairo_line_to(cr, w, y1 - 12)
            cairo.cairo_curve_to(cr, 160, y1 + 44, 80, y1 - 44, 0, y1)
            cairo.cairo_close_path(cr)
            wpat = linear_grad(cr, 0, y0 - 30, 0, y1 + 30, [(0.0, c2, a + 0.25), (1.0, c1, a)])
            cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(wpat)
            # Crisp chrome edge stroke
            cairo.cairo_new_path(cr)
            cairo.cairo_move_to(cr, 0, y0)
            cairo.cairo_curve_to(cr, 80, y0 - 44, 160, y0 + 44, w, y0 - 12)
            cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.92)
            cairo.cairo_set_line_width(cr, 2.0); cairo.cairo_stroke(cr)
        draw_charm(cr, "butterfly", 194, 52, 42, shadow=True)
        draw_charm(cr, "sparkles", 44, 48, 34, shadow=False)
        draw_charm(cr, "star", 44, 274, 34, shadow=True)
        draw_charm(cr, "sparkling_heart", 196, 274, 36, shadow=True)

    elif idx == 9:
        # 10. 2000s Tropical Pink Hibiscus Surf (Roxy / Gel-Pen Summer Y2K!)
        pat = linear_grad(cr, 0, 0, 0, h, [
            (0.0, "#FFF5F0", 1.0), (0.45, "#FFD9EC", 1.0), (1.0, "#FFAAD8", 1.0)
        ])
        cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
        # Retro 2000s pastel sunset stripes in upper sky
        for sy, sh, col in [(24, 10, "#FFFFFF"), (40, 8, "#FFE6F2"), (54, 6, "#FFD1E8")]:
            cairo.cairo_set_source_rgba(cr, *hex_rgb(col), 0.72)
            cairo.cairo_rectangle(cr, 0, sy, w, sh); cairo.cairo_fill(cr)
        # Layered glossy surf wave arcs at bottom
        for ybase, col, a in [(248, "#FFFFFF", 0.55), (272, "#FF8CC8", 0.40), (294, "#FF5CA8", 0.35)]:
            cairo.cairo_new_path(cr)
            cairo.cairo_move_to(cr, 0, ybase)
            cairo.cairo_curve_to(cr, 65, ybase - 24, 175, ybase + 24, w, ybase - 10)
            cairo.cairo_line_to(cr, w, h); cairo.cairo_line_to(cr, 0, h); cairo.cairo_close_path(cr)
            cairo.cairo_set_source_rgba(cr, *hex_rgb(col), a); cairo.cairo_fill(cr)
        draw_charm(cr, "hibiscus", 44, 52, 50, shadow=True)
        draw_charm(cr, "hibiscus", 196, 268, 54, shadow=True)
        draw_charm(cr, "butterfly", 192, 54, 40, shadow=True)
        draw_charm(cr, "sparkles", 46, 274, 32, shadow=False)
        for sx, sy, sr in [(120, 32, 8), (120, 290, 7)]:
            draw_four_point_star(cr, sx, sy, sr, "#FFFFFF", 0.95)

    else:
        # 11. 2000s Charm Bracelet Frame (Curated Glossy Sticker Border!)
        draw_glossy_pink_bg(cr, w, h, grid=True, sparkles=False)
        # Bright pearl inner window
        draw_glossy_pill(cr, 16, 62, w - 32, h - 124, 22, "#FFFFFF", "#FFF7FB", "#FFEAF4", "#F2A8CE", 0.55)
        # Top charm bracelet chain + charms
        cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.9)
        cairo.cairo_set_line_width(cr, 2.5)
        cairo.cairo_move_to(cr, 14, 32); cairo.cairo_curve_to(cr, 80, 44, 160, 44, w - 14, 32); cairo.cairo_stroke(cr)
        cairo.cairo_move_to(cr, 14, h - 32); cairo.cairo_curve_to(cr, 80, h - 44, 160, h - 44, w - 14, h - 32); cairo.cairo_stroke(cr)
        top_charms = [("butterfly", 36, 32, 34), ("pink_heart", 80, 36, 30), ("crown", 120, 34, 34),
                      ("cherry_blossom", 160, 36, 30), ("ribbon", 204, 32, 34)]
        bot_charms = [("cd", 36, h - 32, 34), ("gem", 80, h - 36, 28), ("sparkling_heart", 120, h - 34, 34),
                      ("star", 160, h - 36, 30), ("hibiscus", 204, h - 32, 34)]
        for ch, cx, cy, sz in top_charms + bot_charms:
            draw_charm(cr, ch, cx, cy, sz, shadow=True)

    # Subtle glossy glass sheen on top (no top bar strip!)
    draw_gloss_sheen(cr, w, h, 0.30)
    jpg = surface_to_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


# ---- 3. Render 10 Glossy Pink Y2K Battery Charging Frames (res_154..163) ----
def render_battery_frame(idx: int, max_bytes: int) -> bytes:
    # idx 0..9: 0=empty/outline, 1=full(stock res_155 was full green!), 2..9 = progressive fill 12%..95%
    # Check stock res_154..163: 154=empty(0%), 155=full(100%), 156=10%, 157=20%, 158=32%, 159=45%, 160=58%, 161=70%, 162=82%, 163=92%
    levels = [0.0, 1.0, 0.10, 0.22, 0.34, 0.46, 0.58, 0.70, 0.82, 0.93]
    lvl = levels[idx]
    w, h = 240, 320
    surf, cr = make_canvas(w, h)
    draw_glossy_pink_bg(cr, w, h, grid=True, sparkles=True)

    # Battery cap
    bx, by, bw, bh = 68, 72, 104, 174
    draw_glossy_pill(cr, bx + 32, by - 14, 40, 18, 6, "#FFFFFF", "#FFE2F2", "#F3A7CF", "#D975AA")
    # Battery glass casing
    draw_glossy_pill(cr, bx, by, bw, bh, 18, "#FFFFFF", "#FFF2F8", "#FFE0F0", "#DF7EB1", glass_alpha=0.55)

    # Glossy liquid bubblegum-pink fill inside
    if lvl > 0.01:
        pad = 8
        inner_h = bh - pad * 2
        fh = max(14, inner_h * lvl)
        fy = by + bh - pad - fh
        top_c = "#FF99D1" if lvl >= 0.3 else "#FF85A1"
        mid_c = "#FF4FA3" if lvl >= 0.3 else "#FF4D6D"
        bot_c = "#D81B78" if lvl >= 0.3 else "#C9184A"
        draw_glossy_pill(cr, bx + pad, fy, bw - pad * 2, fh, 11,
                         top_col=top_c, mid_col=mid_c, bot_col=bot_c, border_col="#C2186B", glass_alpha=0.6)

    draw_charm(cr, "bolt", w / 2.0, by + bh / 2.0, 48, shadow=True)
    if lvl >= 0.99:
        draw_charm(cr, "sparkles", bx + bw + 6, by + 10, 32, shadow=False)
        draw_text_centered(cr, "FULL", w / 2.0, 276, 18, "#B81968", "Audiowide-Regular.ttf")
    else:
        pct = f"{int(round(lvl * 100))}%" if lvl > 0 else "CHARGING"
        draw_text_centered(cr, pct, w / 2.0, 276, 17, "#8C1D56", "Audiowide-Regular.ttf")

    jpg = surface_to_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


# ---- 4. Render 6 Glossy Pink Y2K Hourglass Timer Frames (res_135..140, 104x166 BMP) ----
def render_hourglass_bmp(frame: int, bg_surf=None) -> bytes:
    w, h = 104, 166
    surf, cr = make_canvas(w, h)
    if bg_surf is not None:
        # Stock firmware blits res_135..140 over res_133 at (68, 36): copy the exact
        # underlying region so there is zero rectangular box seam.
        cairo.cairo_set_source_surface(cr, bg_surf, -68.0, -36.0)
        cairo.cairo_paint(cr)
    else:
        draw_vibrant_pink_text_bg(cr, w, h, grid=True)
    frac = frame / 5.0  # 0=full top, 1=full bottom

    # Top & bottom chrome-pink caps
    draw_glossy_pill(cr, 14, 10, 76, 14, 7, "#FFFFFF", "#FFD1E8", "#FF7EC3", "#C9488C")
    draw_glossy_pill(cr, 14, 142, 76, 14, 7, "#FFFFFF", "#FFD1E8", "#FF7EC3", "#C9488C")

    # Glass bulbs outline
    cx, mid_y = w / 2.0, h / 2.0
    # Upper sand
    top_lvl = 1.0 - frac
    if top_lvl > 0.04:
        sy = mid_y - 4 - 52 * top_lvl
        hw = 28 * top_lvl + 3
        cairo.cairo_new_path(cr)
        cairo.cairo_move_to(cr, cx - hw, sy)
        cairo.cairo_line_to(cr, cx + hw, sy)
        cairo.cairo_line_to(cr, cx + 2, mid_y - 3)
        cairo.cairo_line_to(cr, cx - 2, mid_y - 3)
        cairo.cairo_close_path(cr)
        p = linear_grad(cr, cx - 26, sy, cx + 26, mid_y, [(0.0, "#FF99D1", 1.0), (1.0, "#FF3E9D", 1.0)])
        cairo.cairo_fill(cr)
        cairo.cairo_pattern_destroy(p)

    # Falling stream
    if 0.0 < frac < 1.0:
        cairo.cairo_set_source_rgba(cr, 1.0, 0.31, 0.64, 0.9)
        cairo.cairo_set_line_width(cr, 2.5)
        cairo.cairo_move_to(cr, cx, mid_y - 3)
        cairo.cairo_line_to(cr, cx, 140)
        cairo.cairo_stroke(cr)

    # Bottom sand pile
    if frac > 0.04:
        bh = 52 * frac
        cairo.cairo_new_path(cr)
        cairo.cairo_move_to(cr, cx, 141 - bh)
        cairo.cairo_line_to(cr, cx + 28, 141)
        cairo.cairo_line_to(cr, cx - 28, 141)
        cairo.cairo_close_path(cr)
        p = linear_grad(cr, cx, 141 - bh, cx, 141, [(0.0, "#FF7EC3", 1.0), (1.0, "#D81B78", 1.0)])
        cairo.cairo_fill(cr)
        cairo.cairo_pattern_destroy(p)

    # Glass contour
    cairo.cairo_set_source_rgba(cr, 0.78, 0.25, 0.55, 0.9)
    cairo.cairo_set_line_width(cr, 2.5)
    cairo.cairo_new_path(cr)
    cairo.cairo_move_to(cr, 22, 24)
    cairo.cairo_curve_to(cr, 22, 62, 46, 72, 48, mid_y)
    cairo.cairo_curve_to(cr, 46, 94, 22, 104, 22, 142)
    cairo.cairo_stroke(cr)
    cairo.cairo_new_path(cr)
    cairo.cairo_move_to(cr, 82, 24)
    cairo.cairo_curve_to(cr, 82, 62, 58, 72, 56, mid_y)
    cairo.cairo_curve_to(cr, 58, 94, 82, 104, 82, 142)
    cairo.cairo_stroke(cr)

    # Specular shine streaks on glass
    cairo.cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.85)
    cairo.cairo_set_line_width(cr, 2.5)
    cairo.cairo_move_to(cr, 30, 32); cairo.cairo_line_to(cr, 35, 56); cairo.cairo_stroke(cr)
    cairo.cairo_move_to(cr, 30, 134); cairo.cairo_line_to(cr, 35, 110); cairo.cairo_stroke(cr)

    bmp = surface_to_bmp_bytes(surf, w, h)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return bmp


# ---- 5. Render 9 2000s Y2K Camera Sticker Frames (res_016..024, 384x480 max-quality JPEG) ----
def render_camera_frame(idx: int, max_bytes: int) -> bytes:
    w, h = 384, 480
    # Render onto transparent RGBA canvas; surface_to_camera_jpeg_fit snaps alpha<140 to pure #000000
    # and blends edges onto light blush (zero black chroma-key halo!) and encodes at -q:v 1.
    surf, cr = make_canvas(w, h)

    if idx == 0:  # res_016: Glossy Pink Polaroid
        draw_glossy_pill(cr, 0, 0, w, h, 0, "#FFF5FA", "#FFD8EC", "#FFB8DC", "#E48AB9", 0.4, outer_shadow=False)
        cairo.cairo_save(cr)
        cairo.cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR)
        cairo.cairo_rectangle(cr, 26, 28, w - 52, 340)
        cairo.cairo_fill(cr)
        cairo.cairo_restore(cr)
        # Crisp white inner border around the Polaroid window
        cairo.cairo_set_source_rgb(cr, 1.0, 1.0, 1.0)
        cairo.cairo_set_line_width(cr, 5)
        cairo.cairo_rectangle(cr, 24, 26, w - 48, 344)
        cairo.cairo_stroke(cr)
        draw_charm(cr, "pink_heart", 52, 424, 52, shadow=False)
        draw_charm(cr, "sparkles", w - 52, 424, 52, shadow=False)
        draw_text_centered(cr, "LYRA CAM", w / 2.0, 424, 26, "#B81968", "Audiowide-Regular.ttf")
    elif idx == 1:  # res_017: Sakura Blossom Purikura Frame
        draw_glossy_pill(cr, 0, 0, w, 52, 0, "#FFFFFF", "#FFD8EC", "#FF9FD2", "#FFFFFF", outer_shadow=False)
        draw_glossy_pill(cr, 0, h - 52, w, 52, 0, "#FFFFFF", "#FFD8EC", "#FF9FD2", "#FFFFFF", outer_shadow=False)
        for cx, cy in [(42, 48), (w - 42, 48), (42, h - 48), (w - 42, h - 48), (w / 2.0, 28)]:
            draw_charm_sticker(cr, "cherry_blossom", cx, cy, 64, border_px=4.5)
    elif idx == 2:  # res_018: Y2K Chrome & Butterflies Purikura Frame
        cairo.cairo_set_source_rgb(cr, 1.0, 0.72, 0.87)
        cairo.cairo_set_line_width(cr, 24)
        cairo.cairo_rectangle(cr, 12, 12, w - 24, h - 24)
        cairo.cairo_stroke(cr)
        cairo.cairo_set_source_rgb(cr, 1.0, 1.0, 1.0)
        cairo.cairo_set_line_width(cr, 5)
        cairo.cairo_rectangle(cr, 22, 22, w - 44, h - 44)
        cairo.cairo_stroke(cr)
        draw_charm_sticker(cr, "butterfly", 62, 62, 76, rot_deg=-15, border_px=4.5)
        draw_charm_sticker(cr, "butterfly", w - 64, h - 64, 76, rot_deg=15, border_px=4.5)
        draw_charm_sticker(cr, "sparkles", w - 56, 56, 56, border_px=4.0)
        draw_charm_sticker(cr, "sparkles", 56, h - 56, 56, border_px=4.0)
    elif idx == 3:  # res_019: Bubblegum Hearts & Ribbons Purikura Frame
        draw_glossy_pill(cr, 0, 0, w, 58, 0, "#FFF2F8", "#FFC2E2", "#FF7EC3", "#FFFFFF", outer_shadow=False)
        draw_glossy_pill(cr, 0, h - 58, w, 58, 0, "#FFF2F8", "#FFC2E2", "#FF7EC3", "#FFFFFF", outer_shadow=False)
        draw_charm_sticker(cr, "ribbon", w / 2.0, 34, 74, border_px=4.5)
        draw_charm_sticker(cr, "sparkling_heart", 52, 32, 50, border_px=4.0)
        draw_charm_sticker(cr, "sparkling_heart", w - 52, 32, 50, border_px=4.0)
        draw_charm_sticker(cr, "heart_ribbon", w / 2.0, h - 32, 60, border_px=4.5)
    elif idx == 4:  # res_020: 2000s Camcorder REC Viewfinder HUD (bold for clean 1.6x downscale)
        L = 52
        for lw, col in [(13, "#FFFFFF"), (7, "#FF4DA6")]:
            r, g, b, _ = hex_rgba(col)
            cairo.cairo_set_source_rgb(cr, r, g, b)
            cairo.cairo_set_line_width(cr, lw)
            for x, y, dx, dy in [(26, 26, 1, 1), (w - 26, 26, -1, 1), (26, h - 26, 1, -1), (w - 26, h - 26, -1, -1)]:
                cairo.cairo_move_to(cr, x, y + dy * L); cairo.cairo_line_to(cr, x, y); cairo.cairo_line_to(cr, x + dx * L, y)
            cairo.cairo_stroke(cr)
        # Solid glossy pill badges for REC and Y2K 2000 so text stays razor-sharp!
        draw_glossy_pill(cr, 42, 36, 120, 42, 21, "#FFFFFF", "#FFE0F0", "#FFB8DC", "#FF4DA6", outer_shadow=False)
        cairo.cairo_set_source_rgb(cr, 1.0, 0.16, 0.48)
        cairo.cairo_arc(cr, 65, 57, 10, 0, 2 * math.pi); cairo.cairo_fill(cr)
        draw_text_centered(cr, "REC", 116, 57, 22, "#B81968", "Audiowide-Regular.ttf", shadow_col=None)
        draw_glossy_pill(cr, w - 186, h - 76, 148, 38, 19, "#FFFFFF", "#FFE0F0", "#FFB8DC", "#FF4DA6", outer_shadow=False)
        draw_text_centered(cr, "Y2K 2000", w - 112, h - 57, 18, "#B81968", "Audiowide-Regular.ttf", shadow_col=None)
        draw_charm_sticker(cr, "star", 58, h - 58, 44, border_px=4.0)
    elif idx == 5:  # res_021: Disco Mirror Ball & Gems Purikura Frame
        cairo.cairo_set_source_rgb(cr, 0.98, 0.78, 0.90)
        cairo.cairo_set_line_width(cr, 20)
        cairo.cairo_rectangle(cr, 10, 10, w - 20, h - 20); cairo.cairo_stroke(cr)
        cairo.cairo_set_source_rgb(cr, 1.0, 1.0, 1.0)
        cairo.cairo_set_line_width(cr, 5)
        cairo.cairo_rectangle(cr, 20, 20, w - 40, h - 40); cairo.cairo_stroke(cr)
        draw_charm_sticker(cr, "mirror_ball", w / 2.0, 50, 78, border_px=4.5)
        draw_charm_sticker(cr, "gem", 54, h - 54, 62, border_px=4.5)
        draw_charm_sticker(cr, "gem", w - 54, h - 54, 62, border_px=4.5)
        draw_charm_sticker(cr, "sparkles", 58, 50, 52, border_px=4.0)
        draw_charm_sticker(cr, "sparkles", w - 58, 50, 52, border_px=4.0)
    elif idx == 6:  # res_022: Heart Cutout Glossy Pink Frame
        draw_glossy_pink_bg(cr, w, h, grid=False, sparkles=True)
        cx, cy, s = w / 2.0, 232.0, 145.0
        def heart_path():
            cairo.cairo_new_path(cr)
            cairo.cairo_move_to(cr, cx, cy + s * 0.85)
            cairo.cairo_curve_to(cr, cx - s * 1.25, cy + s * 0.15, cx - s * 1.15, cy - s * 0.95, cx, cy - s * 0.30)
            cairo.cairo_curve_to(cr, cx + s * 1.15, cy - s * 0.95, cx + s * 1.25, cy + s * 0.15, cx, cy + s * 0.85)
            cairo.cairo_close_path(cr)
        cairo.cairo_save(cr)
        cairo.cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR)
        heart_path(); cairo.cairo_fill(cr)
        cairo.cairo_restore(cr)
        # Crisp glossy white heart rim
        heart_path()
        cairo.cairo_set_source_rgb(cr, 1.0, 1.0, 1.0)
        cairo.cairo_set_line_width(cr, 7)
        cairo.cairo_stroke(cr)
        draw_charm_sticker(cr, "crown", cx, 60, 70, border_px=4.0)
        draw_charm_sticker(cr, "ribbon", cx, h - 54, 70, border_px=4.0)
    elif idx == 7:  # res_023: Cyber CD-ROM & Stars Purikura Frame
        draw_glossy_pill(cr, 0, h - 76, w, 76, 0, "#FFF5FA", "#FFD8EC", "#FF9FD2", "#FFFFFF", outer_shadow=False)
        draw_charm_sticker(cr, "cd", 54, h - 38, 62, border_px=4.0)
        draw_charm_sticker(cr, "sparkles", w - 50, h - 38, 52, border_px=4.0)
        draw_text_centered(cr, "SWEET Y2K", w / 2.0 + 4, h - 38, 24, "#B81968", "Audiowide-Regular.ttf")
        draw_charm_sticker(cr, "star", 48, 48, 54, border_px=4.5)
        draw_charm_sticker(cr, "star", w - 48, 48, 54, border_px=4.5)
    else:  # res_024: Princess Crown & Hibiscus Oval Cutout
        draw_glossy_pink_bg(cr, w, h, grid=False, sparkles=True)
        def oval_path():
            cairo.cairo_save(cr)
            cairo.cairo_translate(cr, w / 2.0, h / 2.0 + 8)
            cairo.cairo_scale(cr, 142.0, 178.0)
            cairo.cairo_new_path(cr)
            cairo.cairo_arc(cr, 0, 0, 1.0, 0, 2 * math.pi)
            cairo.cairo_restore(cr)
        cairo.cairo_save(cr)
        cairo.cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR)
        oval_path(); cairo.cairo_fill(cr)
        cairo.cairo_restore(cr)
        oval_path()
        cairo.cairo_set_source_rgb(cr, 1.0, 1.0, 1.0)
        cairo.cairo_set_line_width(cr, 7)
        cairo.cairo_stroke(cr)
        draw_charm_sticker(cr, "crown", w / 2.0, 44, 74, border_px=4.0)
        draw_charm_sticker(cr, "hibiscus", 56, h - 54, 70, border_px=4.0)
        draw_charm_sticker(cr, "hibiscus", w - 56, h - 54, 70, border_px=4.0)

    jpg = surface_to_camera_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


# ---- 6. Functional System UI Screens ----
def render_splash_jpeg(is_boot: bool, max_bytes: int) -> bytes:
    w, h = 240, 320
    surf, cr = make_canvas(w, h)
    draw_glossy_pink_bg(cr, w, h, grid=True, sparkles=True)
    # Center glossy chrome-pink badge
    draw_glossy_pill(cr, 22, 72, 196, 176, 26, "#FFFFFF", "#FFE8F4", "#FFC4E3", "#E280B5", 0.78)
    draw_charm(cr, "headphone" if is_boot else "sparkling_heart", w / 2.0, 128, 72, shadow=True)
    draw_charm(cr, "sparkles", 182, 96, 34, shadow=False)
    draw_charm(cr, "cd", 58, 98, 30, shadow=False)
    draw_text_centered(cr, "Lyra OS", w / 2.0, 194, 28, "#C2186B", "Audiowide-Regular.ttf")
    sub = "PINK Y2K EDITION" if is_boot else "SEE YOU SOON"
    draw_text_centered(cr, sub, w / 2.0, 224, 12, "#8C3A6B", "MPLUSRounded1c-Bold.ttf")
    jpg = surface_to_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


def render_calculator_jpeg(max_bytes: int) -> bytes:
    w, h = 240, 320
    surf, cr = make_canvas(w, h)
    draw_glossy_pink_bg(cr, w, h, grid=False, sparkles=False)
    # Match stock res_011 EXACT 4x4 button rects so touchscreen taps land dead-center:
    # Stock cols: [(13,64), (67,118), (121,172), (175,226)] (52px wide, 3px gap)
    # Stock rows: [(62,113), (116,167), (170,221), (224,276)] (52px tall, 3px gap)
    # Top LCD box uses rich berry-pink so stock WHITE calculator digits are 100% crisp!
    draw_glossy_pill(cr, 13, 8, 214, 48, 12, "#E84B9B", "#C92478", "#A81660", "#8C124E", 0.25)
    keys = [
        ["7", "8", "9", "÷"],
        ["4", "5", "6", "×"],
        ["1", "2", "3", "-"],
        ["0", ".", "=", "+"],
    ]
    cols = [(13, 64), (67, 118), (121, 172), (175, 226)]
    rows = [(62, 113), (116, 167), (170, 221), (224, 276)]
    for r, (y0, y1) in enumerate(rows):
        for c, (x0, x1) in enumerate(cols):
            lbl = keys[r][c]
            is_op = (c == 3 or lbl == "=")
            bx, by = x0 + 1, y0 + 1
            bw, bh = (x1 - x0) - 1, (y1 - y0) - 1
            if is_op:
                draw_glossy_pill(cr, bx, by, bw, bh, 12, "#FFB3DB", "#FF5CA8", "#DE247E", "#B81968", 0.55)
                draw_text_centered(cr, lbl, bx + bw / 2.0, by + bh / 2.0, 23, "#FFFFFF",
                                   "MPLUSRounded1c-Bold.ttf", shadow_col="#8C124E")
            else:
                draw_glossy_pill(cr, bx, by, bw, bh, 12, "#FFFFFF", "#FFE8F4", "#FFC7E5", "#E284B6", 0.78)
                draw_text_centered(cr, lbl, bx + bw / 2.0, by + bh / 2.0, 23, "#5A123C",
                                   "MPLUSRounded1c-Bold.ttf", shadow_col="#FFFFFF")
    jpg = surface_to_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


def render_tetris_bg_jpeg(max_bytes: int) -> bytes:
    w, h = 240, 320
    surf, cr = make_canvas(w, h)
    draw_vibrant_pink_text_bg(cr, w, h, grid=True)
    # Match stock res_046 EXACT playfield bounds (y=84..259, left box x=8..141, right box x=148..231)
    # Rich berry-pink playfield & SCORE/NEXT panel so stock WHITE score digits & falling blocks pop!
    draw_glossy_pill(cr, 8, 84, 134, 176, 8, "#3B132A", "#2B0D1E", "#1F0916", "#FF85C4", 0.14)
    draw_glossy_pill(cr, 148, 84, 84, 176, 8, "#E84B9B", "#C92478", "#A81660", "#FFB8DE", 0.25)
    draw_text_centered(cr, "SCORE", 190, 102, 11, "#FFFFFF", "Audiowide-Regular.ttf")
    draw_text_centered(cr, "NEXT", 190, 178, 11, "#FFFFFF", "Audiowide-Regular.ttf")
    jpg = surface_to_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


def render_flashlight_jpeg(on: bool, max_bytes: int) -> bytes:
    w, h = 240, 320
    surf, cr = make_canvas(w, h)
    if on:
        # Pure bright pearl-white with soft pink glow rim (actually bright as a real flashlight!)
        pat = radial_grad(cr, w / 2.0, h / 2.0, 20, w / 2.0, h / 2.0, 220, [
            (0.0, "#FFFFFF", 1.0),
            (0.7, "#FFF6FA", 1.0),
            (1.0, "#FFC7E5", 1.0),
        ])
        cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
        draw_glossy_pill(cr, 68, 96, 104, 128, 28, "#FFB8DE", "#FF5CA8", "#E02680", "#B81968", 0.65)
        draw_charm(cr, "sparkles", w / 2.0, 146, 50, shadow=False)
        draw_text_centered(cr, "ON", w / 2.0, 196, 20, "#FFFFFF", "Audiowide-Regular.ttf", shadow_col="#8C124E")
    else:
        draw_glossy_pink_bg(cr, w, h, grid=True, sparkles=True)
        draw_glossy_pill(cr, 68, 96, 104, 128, 28, "#FFFFFF", "#FFE3F2", "#FFC2E2", "#DF7EB1", 0.72)
        draw_charm(cr, "flashlight", w / 2.0, 146, 52, shadow=True)
        draw_text_centered(cr, "OFF", w / 2.0, 196, 20, "#8C1D56", "Audiowide-Regular.ttf")
    jpg = surface_to_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


def render_icon_screen_jpeg(charm: str, title: str, subtitle: str, max_bytes: int, w=240, h=320,
                            vibrant_bg: bool = False) -> bytes:
    surf, cr = make_canvas(w, h)
    if vibrant_bg:
        draw_vibrant_pink_text_bg(cr, w, h, grid=True)
        draw_glossy_pill(cr, 28, 76, w - 56, 168, 24, "#D42A82", "#B51B6B", "#941356", "#FFB8DE", 0.28)
        title_col, sub_col = "#FFFFFF", "#FFE3F2"
    else:
        draw_glossy_pink_bg(cr, w, h, grid=True, sparkles=True)
        draw_glossy_pill(cr, 28, 76, w - 56, 168, 24, "#FFFFFF", "#FFE8F4", "#FFC7E5", "#DF7EB1", 0.75)
        title_col, sub_col = "#B81968", "#7A3058"
    draw_charm(cr, charm, w / 2.0, 134, 72, shadow=True)
    draw_text_centered(cr, title, w / 2.0, 194, 19, title_col, "Audiowide-Regular.ttf")
    if subtitle:
        draw_text_centered(cr, subtitle, w / 2.0, 220, 13, sub_col, "MPLUSRounded1c-Bold.ttf")
    jpg = surface_to_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


def render_calendar_clock_menu(max_bytes: int) -> bytes:
    w, h = 240, 320
    surf, cr = make_canvas(w, h)
    draw_glossy_pink_bg(cr, w, h, grid=True, sparkles=True)
    # Match stock res_015 EXACT icon touch zones: left x=26..101, right x=138..213, y=34..109
    draw_glossy_pill(cr, 20, 30, 88, 86, 16, "#FFFFFF", "#FFE3F2", "#FFB8DC", "#DF7EB1", 0.75)
    draw_charm(cr, "calendar", 64, 63, 44, shadow=True)
    draw_text_centered(cr, "Calendar", 64, 102, 11, "#6E1645", "MPLUSRounded1c-Bold.ttf")
    draw_glossy_pill(cr, 132, 30, 88, 86, 16, "#FFFFFF", "#FFE3F2", "#FFB8DC", "#DF7EB1", 0.75)
    draw_charm(cr, "clock", 176, 63, 44, shadow=True)
    draw_text_centered(cr, "Clock", 176, 102, 11, "#6E1645", "MPLUSRounded1c-Bold.ttf")
    jpg = surface_to_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


def render_notes_landscape(max_bytes: int) -> bytes:
    w, h = 320, 240
    surf, cr = make_canvas(w, h)
    draw_vibrant_pink_text_bg(cr, w, h, grid=False)
    # Vibrant rose-berry chalkboard card so stock WHITE note text is 100% legible!
    draw_glossy_pill(cr, 18, 20, w - 36, h - 40, 18, "#D42A82", "#B51B6B", "#941356", "#FFB8DE", 0.20)
    cairo.cairo_set_source_rgba(cr, 1.0, 0.80, 0.90, 0.30)
    cairo.cairo_set_line_width(cr, 1.0)
    for y in range(60, h - 30, 32):
        cairo.cairo_move_to(cr, 34, y); cairo.cairo_line_to(cr, w - 34, y)
    cairo.cairo_stroke(cr)
    jpg = surface_to_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


def render_picker_overlay(sep: str, max_bytes: int) -> bytes:
    w, h = 240, 320
    surf, cr = make_canvas(w, h)
    # Rich bubblegum-pink backdrop so stock WHITE date/time numbers are 100% crisp!
    draw_vibrant_pink_text_bg(cr, w, h, grid=True)
    # Highlight bar matching stock res_134 / res_152 middle selection band
    draw_glossy_pill(cr, 12, 124, 216, 48, 12, "#FF69B4", "#E6328A", "#C2186B", "#FFFFFF", 0.30)
    draw_text_centered(cr, sep, w / 2.0, 148, 22, "#FFFFFF", "MPLUSRounded1c-Bold.ttf")
    jpg = surface_to_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


def render_puzzle_picture(idx: int, max_bytes: int, w: int = 240, h: int = 240) -> bytes:
    """Distinct, high-contrast 2000s Y2K artworks so every tile in the Sliding Puzzle is easy to identify & solve!"""
    surf, cr = make_canvas(w, h)
    palettes = [
        ("#FFE6F4", "#FFB0DC", "#B86BFF", "#D81B78"),  # 0: Princess Crown (Pink -> Lavender)
        ("#E0F7FF", "#FFB8E0", "#FF69B4", "#0088CC"),  # 1: Y2K Walkman Beats (Sky -> Bubblegum)
        ("#FFF4CC", "#FFC2E2", "#FF5CA8", "#E63E92"),  # 2: Harajuku Butterfly Garden (Lemon -> Hot Pink)
        ("#F2E6FF", "#FFC7E8", "#7C3AED", "#C2186B"),  # 3: Pop-Star Disco Globe (Lilac -> Berry)
        ("#FFF0F8", "#FFC2E3", "#FF4FA3", "#8C1D56"),  # 4: res_042 Charm Collage (240x320)
    ]
    c_top, c_mid, c_bot, c_accent = palettes[idx % len(palettes)]

    # Rich directional sky-to-floor gradient so top vs bottom tiles are instantly distinct
    pat = linear_grad(cr, 0, 0, 0, h, [(0.0, c_top, 1.0), (0.52, c_mid, 1.0), (1.0, c_bot, 1.0)])
    cairo.cairo_rectangle(cr, 0, 0, w, h); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)

    # Distinct diagonal geometric pattern per puzzle
    if idx % 2 == 0:
        # Sunburst rays from center (gives clear angular lines across EVERY tile!)
        cx, cy = w / 2.0, h / 2.0
        for k in range(12):
            a0 = k * (2 * math.pi / 12)
            a1 = a0 + (math.pi / 12)
            cairo.cairo_new_path(cr)
            cairo.cairo_move_to(cr, cx, cy)
            cairo.cairo_line_to(cr, cx + 220 * math.cos(a0), cy + 220 * math.sin(a0))
            cairo.cairo_line_to(cr, cx + 220 * math.cos(a1), cy + 220 * math.sin(a1))
            cairo.cairo_close_path(cr)
            cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.34); cairo.cairo_fill(cr)
    else:
        # Bold pastel diagonal stripes + wave horizon
        cairo.cairo_save(cr)
        cairo.cairo_translate(cr, w / 2.0, h / 2.0); cairo.cairo_rotate(cr, -0.45)
        for sx in range(-260, 260, 36):
            cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.30)
            cairo.cairo_rectangle(cr, sx, -260, 16, 520); cairo.cairo_fill(cr)
        cairo.cairo_restore(cr)

    # Thick glossy colored frame border (makes edge/corner tiles immediately obvious!)
    rounded_rect(cr, 7, 7, w - 14, h - 14, 18)
    cairo.cairo_set_source_rgba(cr, *hex_rgb(c_accent), 0.85)
    cairo.cairo_set_line_width(cr, 6.0); cairo.cairo_stroke(cr)
    rounded_rect(cr, 12, 12, w - 24, h - 24, 14)
    cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.92)
    cairo.cairo_set_line_width(cr, 2.5); cairo.cairo_stroke(cr)

    # Large bold glossy center medallion + tilted chrome orbit (connects middle tiles!)
    cx, cy = w / 2.0, h * 0.48
    draw_chrome_orbit(cr, cx, cy, w * 0.38, h * 0.16, -0.35, c_accent, 0.78, 4.0)
    draw_chrome_orbit(cr, cx, cy, w * 0.38, h * 0.16, -0.35, "#FFFFFF", 0.95, 1.8)
    draw_glossy_pill(cr, cx - 52, cy - 52, 104, 104, 52, "#FFFFFF", "#FFE8F4", "#FFB8DC", c_accent, 0.55)

    # Distinct center hero charm + 4 DIFFERENT corner charms (every corner & edge tile is unique!)
    layouts = [
        ("crown", "cherry_blossom", "butterfly", "gem", "ribbon", "PRINCESS"),
        ("headphone", "cd", "musical_notes", "star", "mirror_ball", "Y2K BEATS"),
        ("butterfly", "hibiscus", "cherry_blossom", "heart_ribbon", "sparkling_heart", "HARAJUKU"),
        ("mirror_ball", "crystal_ball", "crown", "pink_heart", "gem", "DISCO 2000"),
        ("sparkling_heart", "butterfly", "crown", "cd", "hibiscus", "LYRA Y2K"),
    ]
    hero, tl, tr, bl, br, banner = layouts[idx % len(layouts)]
    draw_charm(cr, hero, cx, cy, 78, shadow=True)
    draw_charm(cr, tl, 42, 42, 46, shadow=True)
    draw_charm(cr, tr, w - 42, 42, 46, shadow=True)
    draw_charm(cr, bl, 42, h - 46, 46, shadow=True)
    draw_charm(cr, br, w - 42, h - 46, 46, shadow=True)

    # Crisp bottom title pill (makes bottom-middle tiles unmistakable!)
    draw_glossy_pill(cr, w / 2.0 - 58, h - 38, 116, 24, 12, "#FFFFFF", "#FFE3F2", "#FFB8DC", c_accent, 0.5)
    draw_text_centered(cr, banner, w / 2.0, h - 26, 11.5, c_accent, "Audiowide-Regular.ttf")

    jpg = surface_to_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


def render_plain_bg_jpeg(w: int, h: int, max_bytes: int, grid: bool = True, for_white_text: bool = True) -> bytes:
    surf, cr = make_canvas(w, h)
    if for_white_text:
        draw_vibrant_pink_text_bg(cr, w, h, grid=grid)
    else:
        draw_glossy_pink_bg(cr, w, h, grid=grid, sparkles=True)
    jpg = surface_to_jpeg_fit(surf, max_bytes)
    cairo.cairo_destroy(cr)
    cairo.cairo_surface_destroy(surf)
    return jpg


def render_timer_bg_surface():
    """Render res_133 (240x320 Countdown Timer background) with vibrant pink so white digits pop."""
    w, h = 240, 320
    surf, cr = make_canvas(w, h)
    draw_vibrant_pink_text_bg(cr, w, h, grid=True)
    cairo.cairo_destroy(cr)
    bmp = surface_to_bmp_bytes(surf, w, h)
    return bmp, surf


# ---- 7. NV21 Raw Binary Sprite Encoder & All 50 Game / Paint Sprite Replacements ----
def surface_to_nv21(surf, w: int, h: int, chroma_y: int | None = None) -> bytes:
    """Encode Cairo ARGB32 surface to Denver NV21 (Y plane + interleaved V, U pairs).
    chroma_y: None (opaque), 0x8C (#8C8C8C chroma key), or 0xFF (#FFFFFF chroma key).
    """
    cairo.cairo_surface_flush(surf)
    st = cairo.cairo_image_surface_get_stride(surf)
    ptr = cairo.cairo_image_surface_get_data(surf)
    raw = bytes((ctypes.c_ubyte * (st * h)).from_address(ptr))

    y_plane = bytearray(w * h)
    uv_w = (w + 1) // 2
    uv_h = (h + 1) // 2
    uv_plane = bytearray(uv_w * 2 * uv_h)

    # Precompute unpremultiplied RGB + opacity mask
    rgb_grid = [None] * (w * h)
    for y in range(h):
        row_off = y * st
        for x in range(w):
            i = row_off + x * 4
            b, g, r, a = raw[i], raw[i + 1], raw[i + 2], raw[i + 3]
            if chroma_y is not None and a < 128:
                y_plane[y * w + x] = chroma_y
                rgb_grid[y * w + x] = None
            else:
                if a > 0 and a < 255:
                    r = min(255, (r * 255) // a)
                    g = min(255, (g * 255) // a)
                    b = min(255, (b * 255) // a)
                Y = int(round(0.299 * r + 0.587 * g + 0.114 * b))
                Y = max(0, min(255, Y))
                # Never accidentally collide opaque pixels with chroma-key Y!
                if chroma_y == 0xFF and Y >= 253:
                    Y = 252
                elif chroma_y == 0x8C and Y == 0x8C:
                    Y = 0x8D
                y_plane[y * w + x] = Y
                rgb_grid[y * w + x] = (r, g, b)

    for cy in range(uv_h):
        for cx in range(uv_w):
            us, vs = [], []
            for dy in (0, 1):
                py = cy * 2 + dy
                if py >= h:
                    continue
                for dx in (0, 1):
                    px = cx * 2 + dx
                    if px >= w:
                        continue
                    c = rgb_grid[py * w + px]
                    if c is not None:
                        r, g, b = c
                        U = max(0, min(255, int(round(-0.168736 * r - 0.331264 * g + 0.5 * b + 128))))
                        V = max(0, min(255, int(round(0.5 * r - 0.418688 * g - 0.081312 * b + 128))))
                        us.append(U)
                        vs.append(V)
            idx = (cy * uv_w + cx) * 2
            if not us:
                uv_plane[idx] = 0x80
                uv_plane[idx + 1] = 0x80
            else:
                uv_plane[idx] = sum(vs) // len(vs)      # V first (NV21!)
                uv_plane[idx + 1] = sum(us) // len(us)  # U second

    return bytes(y_plane) + bytes(uv_plane)


def make_transparent_canvas(w: int, h: int):
    surf = cairo.cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h)
    cr = cairo.cairo_create(surf)
    cairo.cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE)
    cairo.cairo_set_source_rgba(cr, 0, 0, 0, 0)
    cairo.cairo_paint(cr)
    cairo.cairo_set_operator(cr, CAIRO_OPERATOR_OVER)
    return surf, cr


def draw_starfighter(cr, w: int, h: int, pointing_up: bool, body_top: str, body_bot: str, wing_col: str, cockpit_col: str):
    """Crisp glossy Y2K cyber-pink jet sprite."""
    cx = w / 2.0
    cairo.cairo_save(cr)
    if not pointing_up:
        cairo.cairo_translate(cr, cx, h / 2.0)
        cairo.cairo_rotate(cr, math.pi)
        cairo.cairo_translate(cr, -cx, -h / 2.0)

    # Outer wings
    cairo.cairo_new_path(cr)
    cairo.cairo_move_to(cr, cx, h * 0.14)
    cairo.cairo_line_to(cr, w - 1.5, h * 0.72)
    cairo.cairo_line_to(cr, w - 2.5, h * 0.86)
    cairo.cairo_line_to(cr, cx + 3.0, h * 0.76)
    cairo.cairo_line_to(cr, cx, h * 0.94)
    cairo.cairo_line_to(cr, cx - 3.0, h * 0.76)
    cairo.cairo_line_to(cr, 2.5, h * 0.86)
    cairo.cairo_line_to(cr, 1.5, h * 0.72)
    cairo.cairo_close_path(cr)
    pat = linear_grad(cr, 0, 0, 0, h, [(0.0, body_top, 1.0), (1.0, wing_col, 1.0)])
    cairo.cairo_fill_preserve(cr)
    cairo.cairo_pattern_destroy(pat)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#7A1248"))
    cairo.cairo_set_line_width(cr, 1.3)
    cairo.cairo_stroke(cr)

    # Central fuselage
    cairo.cairo_new_path(cr)
    cairo.cairo_move_to(cr, cx, 1.5)
    cairo.cairo_line_to(cr, cx + w * 0.18, h * 0.42)
    cairo.cairo_line_to(cr, cx + w * 0.14, h * 0.90)
    cairo.cairo_line_to(cr, cx - w * 0.14, h * 0.90)
    cairo.cairo_line_to(cr, cx - w * 0.18, h * 0.42)
    cairo.cairo_close_path(cr)
    fpat = linear_grad(cr, 0, 0, 0, h, [(0.0, "#FFF5FA", 1.0), (0.5, body_top, 1.0), (1.0, body_bot, 1.0)])
    cairo.cairo_fill_preserve(cr)
    cairo.cairo_pattern_destroy(fpat)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#8C1954"))
    cairo.cairo_set_line_width(cr, 1.1)
    cairo.cairo_stroke(cr)

    # Glossy cockpit gem
    cairo.cairo_save(cr)
    cairo.cairo_translate(cr, cx, h * 0.40)
    cairo.cairo_scale(cr, w * 0.11, h * 0.16)
    cairo.cairo_new_path(cr); cairo.cairo_arc(cr, 0, 0, 1.0, 0, 2 * math.pi)
    cairo.cairo_set_source_rgb(cr, *hex_rgb(cockpit_col)); cairo.cairo_fill(cr)
    cairo.cairo_new_path(cr); cairo.cairo_arc(cr, -0.25, -0.3, 0.35, 0, 2 * math.pi)
    cairo.cairo_set_source_rgba(cr, 1, 1, 1, 0.9); cairo.cairo_fill(cr)
    cairo.cairo_restore(cr)
    cairo.cairo_restore(cr)


def render_res_041_plane() -> bytes:
    """Plane Shooter (res_041, exact 5,610 B, NV21 with 0xFF chroma key)."""
    out = bytearray()

    # [0] 38x32 (1824 B) — Glossy Pink Y2K Starburst Explosion
    s, cr = make_transparent_canvas(38, 32)
    cx, cy = 19.0, 16.0
    cairo.cairo_new_path(cr)
    for k in range(16):
        ang = k * math.pi / 8.0
        rad = 15.0 if k % 2 == 0 else 7.2
        px, py = cx + rad * math.cos(ang), cy + rad * 0.86 * math.sin(ang)
        if k == 0: cairo.cairo_move_to(cr, px, py)
        else: cairo.cairo_line_to(cr, px, py)
    cairo.cairo_close_path(cr)
    pat = radial_grad(cr, cx, cy, 2, cx, cy, 15, [
        (0.0, "#FFF9D6", 1.0), (0.45, "#FF85C8", 1.0), (0.85, "#E61E80", 1.0), (1.0, "#A8105C", 1.0)
    ])
    cairo.cairo_fill_preserve(cr); cairo.cairo_pattern_destroy(pat)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#8C124E")); cairo.cairo_set_line_width(cr, 1.2); cairo.cairo_stroke(cr)
    draw_four_point_star(cr, cx, cy, 7.5, "#FFF5FA", 1.0)
    out.extend(surface_to_nv21(s, 38, 32, chroma_y=0xFF))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [1] 6x14 (126 B) — Hot-Pink Plasma Laser Bolt
    s, cr = make_transparent_canvas(6, 14)
    draw_glossy_pill(cr, 1, 1, 4, 12, 2, "#FFF0F8", "#FF4FA3", "#D81B78", "#9E1256", 0.5)
    out.extend(surface_to_nv21(s, 6, 14, chroma_y=0xFF))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [2] 28x20 (840 B) — Enemy Jet 1 (Pastel Lavender-Pink)
    s, cr = make_transparent_canvas(28, 20)
    draw_starfighter(cr, 28, 20, False, "#E5B8FF", "#9B4DCA", "#C77DFF", "#FF4FA3")
    out.extend(surface_to_nv21(s, 28, 20, chroma_y=0xFF))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [3] 28x20 (840 B) — Enemy Jet 2 (Mint-Aqua Y2K Cyber)
    s, cr = make_transparent_canvas(28, 20)
    draw_starfighter(cr, 28, 20, False, "#B8F2FF", "#2EC4B6", "#64DFDF", "#FF4FA3")
    out.extend(surface_to_nv21(s, 28, 20, chroma_y=0xFF))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [4] 28x20 (840 B) — Enemy Jet 3 (Hot Berry-Coral)
    s, cr = make_transparent_canvas(28, 20)
    draw_starfighter(cr, 28, 20, False, "#FF99BA", "#D81B60", "#FF4D88", "#FFE066")
    out.extend(surface_to_nv21(s, 28, 20, chroma_y=0xFF))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [5] 25x30 (1140 B) — Player Starfighter (Pearl-White & Bubblegum-Pink Hero Jet!)
    s, cr = make_transparent_canvas(25, 30)
    draw_starfighter(cr, 25, 30, True, "#FFD1EB", "#FF4FA3", "#FF85C4", "#5CE1E6")
    out.extend(surface_to_nv21(s, 25, 30, chroma_y=0xFF))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    assert len(out) == 5610, f"res_041 expected 5610, got {len(out)}"
    return bytes(out)


def render_res_044_sokoban() -> bytes:
    """Sokoban (res_044, exact 8,100 B = 6 x 30x30 opaque NV21 tiles)."""
    out = bytearray()

    def draw_floor(cr):
        pat = linear_grad(cr, 0, 0, 30, 30, [(0.0, "#FFF4FA", 1.0), (1.0, "#FFE2F1", 1.0)])
        cairo.cairo_rectangle(cr, 0, 0, 30, 30); cairo.cairo_fill(cr); cairo.cairo_pattern_destroy(pat)
        cairo.cairo_set_source_rgba(cr, 0.94, 0.72, 0.84, 0.45)
        cairo.cairo_set_line_width(cr, 1.0)
        cairo.cairo_rectangle(cr, 0.5, 0.5, 29, 29); cairo.cairo_stroke(cr)

    # [0] Box/Crate — Glossy Bubblegum Pink Gift Box with Ribbon
    s, cr = make_canvas(30, 30)
    draw_floor(cr)
    draw_glossy_pill(cr, 2, 2, 26, 26, 5, "#FFD6EB", "#FF85C4", "#E63E92", "#A81960", 0.55)
    # Cross ribbon
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#FFF5FA"))
    cairo.cairo_rectangle(cr, 12.5, 3, 5, 24); cairo.cairo_fill(cr)
    cairo.cairo_rectangle(cr, 3, 12.5, 24, 5); cairo.cairo_fill(cr)
    draw_four_point_star(cr, 15, 15, 5, "#FF4FA3", 1.0)
    out.extend(surface_to_nv21(s, 30, 30, chroma_y=None))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [1] Target Spot — Pearl Floor with Glowing Hot-Pink Star Target
    s, cr = make_canvas(30, 30)
    draw_floor(cr)
    cairo.cairo_new_path(cr); cairo.cairo_arc(cr, 15, 15, 9.5, 0, 2 * math.pi)
    cairo.cairo_set_source_rgba(cr, 1.0, 0.31, 0.64, 0.28); cairo.cairo_fill(cr)
    cairo.cairo_new_path(cr); cairo.cairo_arc(cr, 15, 15, 6.5, 0, 2 * math.pi)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#FF4FA3")); cairo.cairo_fill(cr)
    draw_four_point_star(cr, 15, 15, 4.5, "#FFFFFF", 1.0)
    out.extend(surface_to_nv21(s, 30, 30, chroma_y=None))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [2] Box on Target — Sparkling Gold-Magenta Gift Box!
    s, cr = make_canvas(30, 30)
    draw_floor(cr)
    draw_glossy_pill(cr, 2, 2, 26, 26, 5, "#FFE875", "#FF5CA8", "#C2186B", "#8C0F4D", 0.6)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#FFF099"))
    cairo.cairo_rectangle(cr, 12.5, 3, 5, 24); cairo.cairo_fill(cr)
    cairo.cairo_rectangle(cr, 3, 12.5, 24, 5); cairo.cairo_fill(cr)
    draw_four_point_star(cr, 15, 15, 6, "#FFFFFF", 1.0)
    out.extend(surface_to_nv21(s, 30, 30, chroma_y=None))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [3] Empty Floor
    s, cr = make_canvas(30, 30)
    draw_floor(cr)
    out.extend(surface_to_nv21(s, 30, 30, chroma_y=None))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [4] Player — Cute 2000s Glossy Pink Charm (Heart-Ribbon / Crown Mascot)
    s, cr = make_canvas(30, 30)
    draw_floor(cr)
    draw_charm(cr, "sparkling_heart", 15, 16, 25, shadow=True)
    out.extend(surface_to_nv21(s, 30, 30, chroma_y=None))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [5] Brick Wall — Glossy Rose-Quartz & Pearl Crystal Blocks
    s, cr = make_canvas(30, 30)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#B84A82"))
    cairo.cairo_rectangle(cr, 0, 0, 30, 30); cairo.cairo_fill(cr)
    draw_glossy_pill(cr, 1, 1, 28, 13, 3, "#FFFFFF", "#FFD4EA", "#F29AC6", "#B84A82", 0.5)
    draw_glossy_pill(cr, 1, 16, 13, 13, 3, "#FFFFFF", "#FFD4EA", "#F29AC6", "#B84A82", 0.5)
    draw_glossy_pill(cr, 16, 16, 13, 13, 3, "#FFFFFF", "#FFD4EA", "#F29AC6", "#B84A82", 0.5)
    out.extend(surface_to_nv21(s, 30, 30, chroma_y=None))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    assert len(out) == 8100, f"res_044 expected 8100, got {len(out)}"
    return bytes(out)


def render_res_047_tetris() -> bytes:
    """Tetris single block (res_047, exact 150 B = 10x10 opaque NV21 glossy bubblegum jewel)."""
    s, cr = make_canvas(10, 10)
    # Paint solid opaque base first so rounded bevel corners never encode as Y=0 black.
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#8C124E"))
    cairo.cairo_rectangle(cr, 0, 0, 10, 10); cairo.cairo_fill(cr)
    draw_glossy_pill(cr, 0, 0, 10, 10, 1.5, "#FFC2E3", "#FF4FA3", "#C9186D", "#8C124E", 0.6, outer_shadow=False)
    data = surface_to_nv21(s, 10, 10, chroma_y=None)
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)
    assert len(data) == 150, f"res_047 expected 150, got {len(data)}"
    return data


def render_res_036_breakout() -> bytes:
    """Breakout (res_036, exact 8,252 B, 25 NV21 sprites, 0x8C chroma key)."""
    out = bytearray(8252)

    def put(off, data):
        out[off:off + len(data)] = data

    # [0] 10x10 (150 B) Hot-Pink Pearl Ball
    s, cr = make_transparent_canvas(10, 10)
    draw_aqua_bubble(cr, 5, 5, 4.5, "#FF3E96", 0.95)
    put(0, surface_to_nv21(s, 10, 10, chroma_y=0x8C))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [1] 10x10 (150 B) Chrome-Pearl Ball
    s, cr = make_transparent_canvas(10, 10)
    draw_aqua_bubble(cr, 5, 5, 4.5, "#FFB3DB", 0.92)
    put(150, surface_to_nv21(s, 10, 10, chroma_y=0x8C))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [2..9] 8x 28x13 (560 B each) Y2K Glossy Candy Bricks
    brick_pal = [
        ("#FFB8DE", "#FF4FA3", "#C2186B"),
        ("#FFD6EB", "#FF7AC3", "#D83B8A"),
        ("#E5CCFF", "#B56BFF", "#7C2AE8"),
        ("#FFD4C4", "#FF7F6B", "#D94343"),
        ("#C2F0FF", "#5CE1E6", "#1FA2B8"),
        ("#FFF0B8", "#FFD166", "#E09F1F"),
        ("#D8F8D8", "#6EE7B7", "#10B981"),
        ("#FFFFFF", "#FFB3DB", "#E65CA3"),
    ]
    for k, (c1, c2, c3) in enumerate(brick_pal):
        s, cr = make_canvas(28, 13)
        cairo.cairo_set_source_rgb(cr, *hex_rgb(c3))
        cairo.cairo_rectangle(cr, 0, 0, 28, 13); cairo.cairo_fill(cr)
        draw_glossy_pill(cr, 0, 0, 28, 13, 2, c1, c2, c3, "#8C1D56", 0.55, outer_shadow=False)
        put(300 + k * 560, surface_to_nv21(s, 28, 13, chroma_y=None))
        cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [10] 48x9 (672 B) Glossy Chrome-Pink Paddle
    s, cr = make_transparent_canvas(48, 9)
    draw_glossy_pill(cr, 0.5, 0.5, 47, 8, 4, "#FFFFFF", "#FF85C4", "#D81B78", "#8C124E", 0.65, outer_shadow=False)
    put(4780, surface_to_nv21(s, 48, 9, chroma_y=0x8C))
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [11..20] 10x 8x10 (120 B each) Score Digits 0..9
    for d in range(10):
        s, cr = make_transparent_canvas(8, 10)
        draw_text_centered(cr, str(d), 4.0, 5.2, 9.5, "#C2186B", "MPLUSRounded1c-Bold.ttf")
        put(5452 + d * 120, surface_to_nv21(s, 8, 10, chroma_y=0x8C))
        cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [21..22] 2x 8x20 (240 B each) Life/Power Bars (0x8C chroma-keyed in stock)
    for k, (c1, c2, c3) in enumerate([("#FFB3DB", "#FF4FA3", "#C2186B"), ("#FFFFFF", "#FFE0F0", "#F2A8CE")]):
        s, cr = make_transparent_canvas(8, 20)
        draw_glossy_pill(cr, 0.5, 0.5, 7, 19, 3, c1, c2, c3, "#A8286B", 0.55, outer_shadow=False)
        put(6652 + k * 240, surface_to_nv21(s, 8, 20, chroma_y=0x8C))
        cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    # [23..24] 2x 28x13 (560 B each) Crystal Diamond Special Bricks (0x8C chroma-keyed in stock)
    for k, tint in enumerate(["#FF4FA3", "#D9A8FF"]):
        s, cr = make_transparent_canvas(28, 13)
        draw_glossy_pill(cr, 0.5, 0.5, 27, 12, 3, "#FFFFFF", "#FFE3F2", tint, "#8C1D56", 0.55, outer_shadow=False)
        draw_four_point_star(cr, 14, 6.5, 5, "#FFFFFF", 1.0)
        put(7132 + k * 560, surface_to_nv21(s, 28, 13, chroma_y=0x8C))
        cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)

    return bytes(out)


def render_res_122_paint_stickers(stock: bytes) -> bytes:
    """Paint App 12 Sticker Stamps (res_122, exact 65,076 B at 0x092438 offsets, NV21 0x8C chroma)."""
    rel, cap = struct.unpack_from("<II", stock, RESOURCE_TABLE + 122 * 8)
    out = bytearray(stock[RESOURCE_TABLE + rel : RESOURCE_TABLE + rel + cap])
    charms_12 = [
        "cherry_blossom", "ribbon", "butterfly", "crown",
        "sparkling_heart", "gem", "mirror_ball", "camera",
        "heart_ribbon", "cd", "hibiscus", "star",
    ]
    for i, ch in enumerate(charms_12):
        off = struct.unpack_from("<H", stock, 0x092438 + i * 2)[0]
        w, h = stock[0x092450 + i * 2], stock[0x092450 + i * 2 + 1]
        s, cr = make_transparent_canvas(w, h)
        draw_charm(cr, ch, w / 2.0, h / 2.0, min(w, h) * 0.90, shadow=False)
        enc = surface_to_nv21(s, w, h, chroma_y=0x8C)
        assert len(enc) == (w * h * 3) // 2
        out[off : off + len(enc)] = enc
        cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)
    assert len(out) == 65076
    return bytes(out)


def render_res_123_pencil() -> bytes:
    """Paint App Stylus Pencil (res_123, 40x40 = 2,400 B NV21, 0x8C chroma)."""
    s, cr = make_transparent_canvas(40, 40)
    cairo.cairo_save(cr)
    cairo.cairo_translate(cr, 20, 20)
    cairo.cairo_rotate(cr, -math.pi / 4.0)
    # Glossy hot-pink pencil barrel
    draw_glossy_pill(cr, -14, -5, 22, 10, 2, "#FFC2E3", "#FF4FA3", "#C2186B", "#7A0F44", 0.55)
    # Pearl eraser tip
    draw_glossy_pill(cr, 8, -5, 7, 10, 3, "#FFFFFF", "#FFE0F0", "#F2A8CE", "#7A0F44", 0.55)
    # Sharpened tip
    cairo.cairo_new_path(cr)
    cairo.cairo_move_to(cr, -14, -5); cairo.cairo_line_to(cr, -21, 0); cairo.cairo_line_to(cr, -14, 5); cairo.cairo_close_path(cr)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#FFE6D4")); cairo.cairo_fill_preserve(cr)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#7A0F44")); cairo.cairo_set_line_width(cr, 1.2); cairo.cairo_stroke(cr)
    cairo.cairo_new_path(cr)
    cairo.cairo_move_to(cr, -18, -2.2); cairo.cairo_line_to(cr, -21, 0); cairo.cairo_line_to(cr, -18, 2.2); cairo.cairo_close_path(cr)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#D81B78")); cairo.cairo_fill(cr)
    cairo.cairo_restore(cr)
    data = surface_to_nv21(s, 40, 40, chroma_y=0x8C)
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)
    assert len(data) == 2400
    return data


def render_res_124_eraser() -> bytes:
    """Paint App Eraser (res_124, 40x40 = 2,400 B NV21, 0x8C chroma)."""
    s, cr = make_transparent_canvas(40, 40)
    cairo.cairo_save(cr)
    cairo.cairo_translate(cr, 20, 20)
    cairo.cairo_rotate(cr, -math.pi / 4.0)
    draw_glossy_pill(cr, -16, -9, 32, 18, 5, "#FFFFFF", "#FFE0F0", "#FFB3DB", "#8C1D56", 0.55)
    # Hot-pink sleeve half
    draw_glossy_pill(cr, -2, -9, 18, 18, 4, "#FFA6D5", "#FF4FA3", "#C2186B", "#8C1D56", 0.5)
    cairo.cairo_restore(cr)
    data = surface_to_nv21(s, 40, 40, chroma_y=0x8C)
    cairo.cairo_destroy(cr); cairo.cairo_surface_destroy(s)
    assert len(data) == 2400
    return data


# ---- 8. Stock OS 71-Icon UI Atlas (res_121, 8-bpp Palette res_125) ----
def parse_palette_125(pal_bytes: bytes):
    pal = []
    for i in range(256):
        v, a = struct.unpack_from("<HH", pal_bytes, i * 4)
        r = ((v >> 11) & 31) * 255 // 31
        g = ((v >> 5) & 63) * 255 // 63
        b = (v & 31) * 255 // 31
        pal.append((r, g, b, a))
    return pal


def surface_to_pal125(surf, w: int, h: int, pal) -> bytes:
    """Quantize Cairo ARGB32 surface into res_125 8-bpp palette indices (0 = transparent)."""
    cairo.cairo_surface_flush(surf)
    st = cairo.cairo_image_surface_get_stride(surf)
    ptr = cairo.cairo_image_surface_get_data(surf)
    raw = bytes((ctypes.c_ubyte * (st * h)).from_address(ptr))
    opaque_entries = [(i, r, g, b) for i, (r, g, b, a) in enumerate(pal) if a >= 28]
    cache = {}
    out = bytearray(w * h)
    for y in range(h):
        row = y * st
        for x in range(w):
            p = row + x * 4
            b, g, r, a = raw[p], raw[p + 1], raw[p + 2], raw[p + 3]
            if a < 110:
                out[y * w + x] = 0
                continue
            if a < 255:
                r = min(255, (r * 255) // a)
                g = min(255, (g * 255) // a)
                b = min(255, (b * 255) // a)
            key = (r >> 2, g >> 2, b >> 2)
            idx = cache.get(key)
            if idx is None:
                best_d = 1 << 30
                best_i = 251
                for i, pr, pg, pb in opaque_entries:
                    dr, dg, db = r - pr, g - pg, b - pb
                    d = dr * dr * 3 + dg * dg * 4 + db * db * 2
                    if d < best_d:
                        best_d = d
                        best_i = i
                cache[key] = best_i
                idx = best_i
            out[y * w + x] = idx
    return bytes(out)


def render_res_121_ui_atlas(stock: bytes, pal_125_bytes: bytes) -> bytes:
    """Re-theme all green/blue/brown/yellow stock UI icons & Snake sprites in res_121 to Glossy Pink Y2K!"""
    rel, cap = struct.unpack_from("<II", stock, RESOURCE_TABLE + 121 * 8)
    out = bytearray(stock[RESOURCE_TABLE + rel : RESOURCE_TABLE + rel + cap])
    pal = parse_palette_125(pal_125_bytes)

    def put_icon(icon_idx: int, surf):
        w, h, off = struct.unpack_from("<3I", out, icon_idx * 12)
        enc = surface_to_pal125(surf, w, h, pal)
        assert len(enc) == w * h
        out[off : off + w * h] = enc
        cairo.cairo_surface_destroy(surf)

    # #00..#06 (14x14): Snake game sprites — Glossy Pink Y2K Ribbon Snake & Glowing Berry Heart Apple!
    # #00 Snake body
    s, cr = make_transparent_canvas(14, 14)
    draw_aqua_bubble(cr, 7, 7, 5.8, "#FF69B4", 0.95)
    cairo.cairo_destroy(cr); put_icon(0, s)
    # #01 Snake tail
    s, cr = make_transparent_canvas(14, 14)
    draw_aqua_bubble(cr, 7, 7, 4.4, "#E6A1C5", 0.95)
    cairo.cairo_destroy(cr); put_icon(1, s)
    # #02..#05 Snake heads (left, right, up, down)
    for idx_h, (ex1, ey1, ex2, ey2) in [
        (2, (4.5, 4.5, 4.5, 9.5)),
        (3, (9.5, 4.5, 9.5, 9.5)),
        (4, (4.5, 4.5, 9.5, 4.5)),
        (5, (4.5, 9.5, 9.5, 9.5)),
    ]:
        s, cr = make_transparent_canvas(14, 14)
        draw_aqua_bubble(cr, 7, 7, 6.2, "#E6328A", 0.98)
        for ex, ey in ((ex1, ey1), (ex2, ey2)):
            cairo.cairo_new_path(cr); cairo.cairo_arc(cr, ex, ey, 1.8, 0, 2 * math.pi)
            cairo.cairo_set_source_rgb(cr, 1, 1, 1); cairo.cairo_fill(cr)
            cairo.cairo_new_path(cr); cairo.cairo_arc(cr, ex, ey, 0.9, 0, 2 * math.pi)
            cairo.cairo_set_source_rgb(cr, *hex_rgb("#5C0F3B")); cairo.cairo_fill(cr)
        cairo.cairo_destroy(cr); put_icon(idx_h, s)
    # #06 Snake food (Bright Glossy Berry-Pink Heart / Gem Apple)
    s, cr = make_transparent_canvas(14, 14)
    draw_charm(cr, "sparkling_heart", 7, 7.5, 13, shadow=False)
    cairo.cairo_destroy(cr); put_icon(6, s)

    # #08 (24x24) Pause & #09 (24x24) Play — Hot Pink with white highlight
    s, cr = make_transparent_canvas(24, 24)
    draw_glossy_pill(cr, 4, 3, 6, 18, 2, "#FFB8DE", "#FF69B4", "#E6328A", "#8C1D56", 0.4)
    draw_glossy_pill(cr, 14, 3, 6, 18, 2, "#FFB8DE", "#FF69B4", "#E6328A", "#8C1D56", 0.4)
    cairo.cairo_destroy(cr); put_icon(8, s)
    s, cr = make_transparent_canvas(24, 24)
    cairo.cairo_new_path(cr); cairo.cairo_move_to(cr, 5, 3); cairo.cairo_line_to(cr, 20, 12); cairo.cairo_line_to(cr, 5, 21); cairo.cairo_close_path(cr)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#FF69B4")); cairo.cairo_fill_preserve(cr)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#8C1D56")); cairo.cairo_set_line_width(cr, 1.4); cairo.cairo_stroke(cr)
    cairo.cairo_destroy(cr); put_icon(9, s)

    # #10 (32x32) Toggle OFF & #11 (32x32) Toggle ON — Blush Pink OFF / Hot Pink ON
    for idx_t, on in ((10, False), (11, True)):
        s, cr = make_transparent_canvas(32, 32)
        if on:
            draw_glossy_pill(cr, 2, 7, 28, 18, 9, "#FFB8DE", "#FF69B4", "#E6328A", "#8C1D56", 0.4)
            kx = 21
        else:
            draw_glossy_pill(cr, 2, 7, 28, 18, 9, "#FFFFFF", "#E6A1C5", "#C5A1C5", "#A8547E", 0.35)
            kx = 11
        cairo.cairo_new_path(cr); cairo.cairo_arc(cr, kx, 16, 6.5, 0, 2 * math.pi)
        cairo.cairo_set_source_rgb(cr, 1, 1, 1); cairo.cairo_fill_preserve(cr)
        cairo.cairo_set_source_rgb(cr, *hex_rgb("#8C1D56")); cairo.cairo_set_line_width(cr, 1.0); cairo.cairo_stroke(cr)
        cairo.cairo_destroy(cr); put_icon(idx_t, s)

    # #12..#17 (32x32): Status-Bar Battery Icons (0, 1, 2, 3, 4 bars + Charging)
    for k, idx_b in enumerate(range(12, 18)):
        s, cr = make_transparent_canvas(32, 32)
        # Battery shell outline (white with dark-berry border)
        border = "#E6328A" if k <= 1 else "#FFFFFF"
        rounded_rect(cr, 3, 9, 23, 14, 3)
        cairo.cairo_set_source_rgb(cr, *hex_rgb("#8C1D56")); cairo.cairo_fill_preserve(cr)
        cairo.cairo_set_source_rgb(cr, *hex_rgb(border)); cairo.cairo_set_line_width(cr, 1.8); cairo.cairo_stroke(cr)
        cairo.cairo_set_source_rgb(cr, *hex_rgb(border))
        cairo.cairo_rectangle(cr, 26, 13, 3, 6); cairo.cairo_fill(cr)
        if k == 5:
            # Charging bolt in bright pink/white
            cairo.cairo_new_path(cr)
            cairo.cairo_move_to(cr, 16, 11); cairo.cairo_line_to(cr, 10, 17); cairo.cairo_line_to(cr, 14, 17)
            cairo.cairo_line_to(cr, 12, 21); cairo.cairo_line_to(cr, 19, 15); cairo.cairo_line_to(cr, 15, 15); cairo.cairo_close_path(cr)
            cairo.cairo_set_source_rgb(cr, *hex_rgb("#FF69B4")); cairo.cairo_fill(cr)
        elif k > 0:
            bar_col = "#E6328A" if k == 1 else "#FF69B4"
            for b in range(k):
                cairo.cairo_set_source_rgb(cr, *hex_rgb(bar_col))
                cairo.cairo_rectangle(cr, 6 + b * 4.5, 12, 3.2, 8); cairo.cairo_fill(cr)
        cairo.cairo_destroy(cr); put_icon(idx_b, s)

    # #27..#28 (132x104): Camera Focus Corners (Hot Pink & Soft Pink)
    for idx_f, col in ((27, "#E6328A"), (28, "#FF69B4")):
        s, cr = make_transparent_canvas(132, 104)
        cairo.cairo_set_source_rgb(cr, *hex_rgb(col))
        cairo.cairo_set_line_width(cr, 3.5)
        L = 16
        for (x0, y0, dx, dy) in [(2, 2, 1, 1), (130, 2, -1, 1), (2, 102, 1, -1), (130, 102, -1, -1)]:
            cairo.cairo_move_to(cr, x0, y0 + dy * L); cairo.cairo_line_to(cr, x0, y0); cairo.cairo_line_to(cr, x0 + dx * L, y0)
        cairo.cairo_stroke(cr)
        cairo.cairo_destroy(cr); put_icon(idx_f, s)

    # #36, #37, #39 (40x24): Camera Resolution Badges (1080P, 720P, VGA) -> Glossy Pink!
    for idx_r, txt in ((36, "1080P"), (37, "720P"), (39, "VGA")):
        s, cr = make_transparent_canvas(40, 24)
        draw_glossy_pill(cr, 1, 2, 38, 20, 5, "#FF69B4", "#E6328A", "#8C1D56", "#FFFFFF", 0.35)
        draw_text_centered(cr, txt, 20, 12.5, 8.5 if len(txt) > 4 else 9.5, "#FFFFFF", "MPLUSRounded1c-Bold.ttf")
        cairo.cairo_destroy(cr); put_icon(idx_r, s)

    # #42 (32x32): Video Check Icon -> Hot Pink Check!
    s, cr = make_transparent_canvas(32, 32)
    draw_glossy_pill(cr, 3, 5, 26, 22, 5, "#E6A1C5", "#A8547E", "#8C1D56", "#FFFFFF", 0.3)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#FF69B4")); cairo.cairo_set_line_width(cr, 3.2)
    cairo.cairo_move_to(cr, 8, 16); cairo.cairo_line_to(cr, 13, 21); cairo.cairo_line_to(cr, 24, 10); cairo.cairo_stroke(cr)
    cairo.cairo_destroy(cr); put_icon(42, s)

    # #50 (72x48): THE BIG GREEN TICK / OK BUTTON -> Glossy Bubblegum-Pink Y2K OK Checkmark Pill!!
    s, cr = make_transparent_canvas(72, 48)
    draw_glossy_pill(cr, 2, 2, 68, 44, 14, "#E6A1C5", "#FF69B4", "#E6328A", "#8C1D56", 0.45)
    # Bold crisp white checkmark with subtle berry outline
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#8C1D56")); cairo.cairo_set_line_width(cr, 8.0)
    cairo.cairo_move_to(cr, 19, 25); cairo.cairo_line_to(cr, 31, 36); cairo.cairo_line_to(cr, 54, 13); cairo.cairo_stroke(cr)
    cairo.cairo_set_source_rgb(cr, 1, 1, 1); cairo.cairo_set_line_width(cr, 5.0)
    cairo.cairo_move_to(cr, 19, 25); cairo.cairo_line_to(cr, 31, 36); cairo.cairo_line_to(cr, 54, 13); cairo.cairo_stroke(cr)
    cairo.cairo_destroy(cr); put_icon(50, s)

    # #51 & #67 (40x40): Back / Undo Curved Arrows -> Glossy Pink Y2K Pill Arrows!
    for idx_a, bg1, bg2 in ((51, "#FF69B4", "#E6328A"), (67, "#E6A1C5", "#FF69B4")):
        s, cr = make_transparent_canvas(40, 40)
        draw_glossy_pill(cr, 3, 3, 34, 34, 10, "#FFFFFF", bg1, bg2, "#8C1D56", 0.4)
        cairo.cairo_new_path(cr)
        cairo.cairo_move_to(cr, 11, 19); cairo.cairo_line_to(cr, 20, 11); cairo.cairo_line_to(cr, 20, 16)
        cairo.cairo_line_to(cr, 29, 16); cairo.cairo_line_to(cr, 29, 28); cairo.cairo_line_to(cr, 24, 28)
        cairo.cairo_line_to(cr, 24, 21); cairo.cairo_line_to(cr, 20, 21); cairo.cairo_line_to(cr, 20, 26); cairo.cairo_close_path(cr)
        cairo.cairo_set_source_rgb(cr, 1, 1, 1); cairo.cairo_fill_preserve(cr)
        cairo.cairo_set_source_rgb(cr, *hex_rgb("#8C1D56")); cairo.cairo_set_line_width(cr, 1.3); cairo.cairo_stroke(cr)
        cairo.cairo_destroy(cr); put_icon(idx_a, s)

    # #52 (40x40): Paint Color Palette Button -> Glossy Pink Y2K Pastel Swatch Wheel!
    s, cr = make_transparent_canvas(40, 40)
    draw_glossy_pill(cr, 3, 3, 34, 34, 10, "#FFFFFF", "#E6A1C5", "#FF69B4", "#8C1D56", 0.4, outer_shadow=False)
    swatches = [
        (20.0, 12.5, "#E6328A"),
        (27.0, 17.5, "#FF69B4"),
        (24.5, 26.0, "#FFFFFF"),
        (15.5, 26.0, "#A8547E"),
        (13.0, 17.5, "#8C1D56"),
    ]
    for sx, sy, scol in swatches:
        cairo.cairo_new_path(cr); cairo.cairo_arc(cr, sx, sy, 3.6, 0, 2 * math.pi)
        cairo.cairo_set_source_rgb(cr, *hex_rgb(scol)); cairo.cairo_fill_preserve(cr)
        cairo.cairo_set_source_rgb(cr, 1, 1, 1); cairo.cairo_set_line_width(cr, 1.0); cairo.cairo_stroke(cr)
    cairo.cairo_destroy(cr); put_icon(52, s)

    # #66 & #68 (40x40): Prev / Next Arrows -> Glossy Pink Triangles!
    for idx_p, left in ((66, True), (68, False)):
        s, cr = make_transparent_canvas(40, 40)
        draw_glossy_pill(cr, 3, 3, 34, 34, 10, "#FFFFFF", "#FF69B4", "#E6328A", "#8C1D56", 0.4)
        cairo.cairo_new_path(cr)
        if left:
            cairo.cairo_move_to(cr, 12, 20); cairo.cairo_line_to(cr, 26, 11); cairo.cairo_line_to(cr, 26, 29)
        else:
            cairo.cairo_move_to(cr, 28, 20); cairo.cairo_line_to(cr, 14, 11); cairo.cairo_line_to(cr, 14, 29)
        cairo.cairo_close_path(cr)
        cairo.cairo_set_source_rgb(cr, 1, 1, 1); cairo.cairo_fill_preserve(cr)
        cairo.cairo_set_source_rgb(cr, *hex_rgb("#8C1D56")); cairo.cairo_set_line_width(cr, 1.3); cairo.cairo_stroke(cr)
        cairo.cairo_destroy(cr); put_icon(idx_p, s)

    # #61 Eraser, #63 Pencil, #64 Photo Album, #65 Trash, #69 Save/Delete Box, #70 Stickers Button
    # #61 Eraser (40x40)
    s, cr = make_transparent_canvas(40, 40)
    cairo.cairo_save(cr); cairo.cairo_translate(cr, 20, 20); cairo.cairo_rotate(cr, -math.pi / 4.0)
    draw_glossy_pill(cr, -15, -8, 30, 16, 4, "#FFFFFF", "#E6A1C5", "#FF69B4", "#8C1D56", 0.45)
    draw_glossy_pill(cr, -1, -8, 16, 16, 3, "#FF69B4", "#E6328A", "#8C1D56", "#8C1D56", 0.35)
    cairo.cairo_restore(cr); cairo.cairo_destroy(cr); put_icon(61, s)

    # #63 Pencil (40x40)
    s, cr = make_transparent_canvas(40, 40)
    cairo.cairo_save(cr); cairo.cairo_translate(cr, 20, 20); cairo.cairo_rotate(cr, -math.pi / 4.0)
    draw_glossy_pill(cr, -13, -5, 21, 10, 2, "#E6A1C5", "#FF69B4", "#E6328A", "#8C1D56", 0.45)
    draw_glossy_pill(cr, 8, -5, 6, 10, 2, "#FFFFFF", "#E6A1C5", "#E6A1C5", "#8C1D56", 0.4)
    cairo.cairo_new_path(cr); cairo.cairo_move_to(cr, -13, -5); cairo.cairo_line_to(cr, -20, 0); cairo.cairo_line_to(cr, -13, 5); cairo.cairo_close_path(cr)
    cairo.cairo_set_source_rgb(cr, 1, 1, 1); cairo.cairo_fill_preserve(cr)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#8C1D56")); cairo.cairo_set_line_width(cr, 1.3); cairo.cairo_stroke(cr)
    cairo.cairo_restore(cr); cairo.cairo_destroy(cr); put_icon(63, s)

    # #64 Photo Album (40x40)
    s, cr = make_transparent_canvas(40, 40)
    draw_glossy_pill(cr, 4, 4, 32, 32, 8, "#FFFFFF", "#E6A1C5", "#FF69B4", "#8C1D56", 0.4)
    draw_charm(cr, "picture", 20, 20, 24, shadow=False)
    cairo.cairo_destroy(cr); put_icon(64, s)

    # #65 Trash Bin (40x40)
    s, cr = make_transparent_canvas(40, 40)
    draw_glossy_pill(cr, 4, 4, 32, 32, 8, "#FFFFFF", "#E6A1C5", "#FF69B4", "#8C1D56", 0.4)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#8C1D56"))
    rounded_rect(cr, 11, 12, 18, 3, 1); cairo.cairo_fill(cr)
    rounded_rect(cr, 16, 9, 8, 3, 1); cairo.cairo_fill(cr)
    rounded_rect(cr, 13, 16, 14, 15, 2); cairo.cairo_fill(cr)
    cairo.cairo_set_source_rgb(cr, 1, 1, 1); cairo.cairo_set_line_width(cr, 1.8)
    for lx in (16.5, 20.0, 23.5):
        cairo.cairo_move_to(cr, lx, 18.5); cairo.cairo_line_to(cr, lx, 28.5)
    cairo.cairo_stroke(cr)
    cairo.cairo_destroy(cr); put_icon(65, s)

    # #69 Save/Delete Dialog (96x72)
    s, cr = make_transparent_canvas(96, 72)
    draw_glossy_pill(cr, 2, 2, 92, 68, 12, "#FFFFFF", "#FFFFFF", "#E6A1C5", "#E6328A", 0.35)
    # Left Save checkmark button
    draw_glossy_pill(cr, 10, 14, 34, 44, 9, "#E6A1C5", "#FF69B4", "#E6328A", "#8C1D56", 0.4)
    cairo.cairo_set_source_rgb(cr, 1, 1, 1); cairo.cairo_set_line_width(cr, 4.0)
    cairo.cairo_move_to(cr, 18, 36); cairo.cairo_line_to(cr, 25, 43); cairo.cairo_line_to(cr, 37, 27); cairo.cairo_stroke(cr)
    # Right Delete bin button
    draw_glossy_pill(cr, 52, 14, 34, 44, 9, "#FFFFFF", "#E6A1C5", "#A8547E", "#8C1D56", 0.4)
    cairo.cairo_set_source_rgb(cr, *hex_rgb("#8C1D56"))
    rounded_rect(cr, 61, 25, 16, 3, 1); cairo.cairo_fill(cr)
    rounded_rect(cr, 65, 22, 8, 3, 1); cairo.cairo_fill(cr)
    rounded_rect(cr, 63, 29, 12, 16, 2); cairo.cairo_fill(cr)
    cairo.cairo_set_source_rgb(cr, 1, 1, 1); cairo.cairo_set_line_width(cr, 1.6)
    for lx in (66, 69, 72):
        cairo.cairo_move_to(cr, lx, 31.5); cairo.cairo_line_to(cr, lx, 42.5)
    cairo.cairo_stroke(cr)
    cairo.cairo_destroy(cr); put_icon(69, s)

    # #70 Paint Sticker Button (40x40) -> Sakura Charm!
    s, cr = make_transparent_canvas(40, 40)
    draw_charm(cr, "cherry_blossom", 20, 20, 36, shadow=False)
    cairo.cairo_destroy(cr); put_icon(70, s)

    assert len(out) == 104208
    return bytes(out)


def render_res_114_touch_sound() -> bytes:
    """Glossy Y2K Waterdrop / Bubble Pop touch sound (res_114, exact 1,932 B, 16 kHz 16-bit mono WAV)."""
    sr = 16000
    n = 944  # 59.0 ms -> 44 + 944*2 = 1,932 bytes exact
    samples = []
    phase1 = 0.0
    phase2 = 0.0
    for i in range(n):
        t = i / sr
        u = min(1.0, t / 0.044)
        f = 650.0 * ((1420.0 / 650.0) ** (u ** 0.85))
        phase1 += 2.0 * math.pi * f / sr
        phase2 += 2.0 * math.pi * (f * 2.0) / sr
        env = (1.0 - math.exp(-t / 0.0028)) * math.exp(-t / 0.0145)
        shimmer = 0.14 * math.exp(-t / 0.008) * math.sin(phase2)
        samples.append(env * (math.sin(phase1) + shimmer))
    for i in range(16):
        samples[i] *= 0.5 * (1.0 - math.cos(math.pi * i / 16.0))
    for i in range(32):
        samples[n - 1 - i] *= 0.5 * (1.0 - math.cos(math.pi * i / 32.0))
    peak = max(abs(x) for x in samples) or 1.0
    scale = (32767.0 * 0.48) / peak
    pcm = struct.pack(f"<{n}h", *[max(-32768, min(32767, int(round(x * scale)))) for x in samples])
    hdr = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF", 36 + len(pcm), b"WAVE",
        b"fmt ", 16, 1, 1, sr, sr * 2, 2, 16,
        b"data", len(pcm),
    )
    blob = hdr + pcm
    assert len(blob) == 1932, f"res_114 must be 1932 B, got {len(blob)}"
    return blob


def main():
    stock = STOCK_ROM.read_bytes()
    ICONS_OUT.mkdir(parents=True, exist_ok=True)

    # 1. Render all 32 BMP Icons (res_026..031, res_049..074) — 100% uniform glossy pink Y2K tiles!
    os_icons = {
        49: ("hourglass", False, None),
        50: ("open_book", False, None),           # Ebook Reader
        51: ("alarm_clock", False, None),
        52: ("microphone", False, None),
        53: ("calculator", False, None),
        54: ("calendar", False, None),
        55: ("flashlight", False, None),
        56: ("compass", False, None),
        57: ("headphone", False, None),           # Lyra OS Music
        58: ("palette", False, None),
        59: ("camera", False, None),
        60: ("keyboard", False, None),
        61: ("airplane", False, None),
        62: ("picture", False, None),
        63: ("puzzle", False, None),
        64: ("gear", False, None),
        65: ("snake", False, None),
        66: ("package", False, None),
        67: ("stopwatch", False, None),
        68: ("books", False, None),
        69: ("joystick", False, None),
        70: ("ribbon", False, None),              # Pink bow for Themes!
        71: ("clock", False, None),
        72: ("video", False, None),
    }
    game_icons = {
        26: ("headphone", False, None),           # Game 4 / Lyra OS
        27: ("compass", False, None),
        28: ("airplane", False, None),
        29: ("package", False, None),
        30: ("joystick", False, None),
        31: ("gamepad", False, None),
    }
    for rid, (charm, hero, extra) in os_icons.items():
        bmp = render_charm_icon_bmp(68, charm, hero=hero, extra_charm=extra)
        cap = stock_slot_capacity(stock, rid)
        assert len(bmp) <= cap, f"res_{rid:03d} ({len(bmp)}) > {cap}"
        (ICONS_OUT / f"res_{rid:03d}.bmp").write_bytes(bmp)
    for rid, (charm, hero, extra) in game_icons.items():
        bmp = render_charm_icon_bmp(120, charm, hero=hero, extra_charm=extra)
        cap = stock_slot_capacity(stock, rid)
        assert len(bmp) <= cap, f"res_{rid:03d} ({len(bmp)}) > {cap}"
        (ICONS_OUT / f"res_{rid:03d}.bmp").write_bytes(bmp)
    (ICONS_OUT / "res_073.bmp").write_bytes(render_arrow_bmp(True))
    (ICONS_OUT / "res_074.bmp").write_bytes(render_arrow_bmp(False))
    print("Rendered 32 glossy 2000s charm BMP icons -> denver_lyra_native/assets/icons/")

    # 2. Build system_theme.zip (all 102 image resources + Y2K pink UI palettes 125/126 + clean sans font 129)
    theme_entries: dict[int, bytes] = {}

    # Stock OS UI overlay palettes (res_125, res_126): replace blue/gray/orange with Y2K berry/bubblegum pink
    def rgb565(r: int, g: int, b: int) -> int:
        return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)

    y2k_palette_overrides = {
        0x3D0: rgb565(0x8C, 0x1D, 0x56),  # [244] deep berry rose (was dark blue #00285A)
        0x3D4: rgb565(0xE6, 0x32, 0x8A),  # [245] hot glossy pink (was bright blue #0081E6)
        0x3D8: rgb565(0xA8, 0x54, 0x7E),  # [246] rosy mauve panel (was gray #737573)
        0x3DC: rgb565(0xFF, 0x69, 0xB4),  # [247] bubblegum pink highlight (was orange #EEAE10)
    }
    for pal_id in (125, 126):
        rel, cap = struct.unpack_from("<II", stock, RESOURCE_TABLE + pal_id * 8)
        off = RESOURCE_TABLE + rel
        pal = bytearray(stock[off:off + cap])
        for p_off, val in y2k_palette_overrides.items():
            struct.pack_into("<H", pal, p_off, val)
        theme_entries[pal_id] = bytes(pal)

    # Keep hand-hinted bold Stock res_129 launcher font (do NOT overwrite with thin 1px backup 129.bin)

    # Shared glossy pink base JPEGs
    base_240x320 = render_plain_bg_jpeg(240, 320, 12000, grid=True)

    # Functional screens
    theme_entries[1] = render_icon_screen_jpeg("alarm_clock", "ALARM", "Wake Up!", stock_slot_capacity(stock, 1), vibrant_bg=True)
    for rid in range(2, 11):
        theme_entries[rid] = render_plain_bg_jpeg(240, 320, stock_slot_capacity(stock, rid))
    theme_entries[11] = render_calculator_jpeg(stock_slot_capacity(stock, 11))
    theme_entries[12] = render_plain_bg_jpeg(240, 320, stock_slot_capacity(stock, 12), grid=False)
    theme_entries[15] = render_calendar_clock_menu(stock_slot_capacity(stock, 15))

    # 9 Camera Sticker Frames (res_016..024)
    for i, rid in enumerate(range(16, 25)):
        theme_entries[rid] = render_camera_frame(i, stock_slot_capacity(stock, rid))

    theme_entries[25] = base_240x320
    # 4 Distinct, High-Contrast Solvable Sliding Puzzle Pictures (res_032..035, 240x240) + res_042 (240x320)
    for i, rid in enumerate(range(32, 36)):
        theme_entries[rid] = render_puzzle_picture(i, stock_slot_capacity(stock, rid), 240, 240)
    theme_entries[42] = render_puzzle_picture(4, stock_slot_capacity(stock, 42), 240, 320)
    theme_entries[46] = render_tetris_bg_jpeg(stock_slot_capacity(stock, 46))

    # Unused vocab flashcards (res_075..110) -> clean glossy pink base
    for rid in range(75, 111):
        cap = stock_slot_capacity(stock, rid)
        theme_entries[rid] = base_240x320 if len(base_240x320) <= cap else render_plain_bg_jpeg(240, 320, cap)

    # Flashlight OFF / ON (res_111..112)
    theme_entries[111] = render_flashlight_jpeg(False, stock_slot_capacity(stock, 111))
    theme_entries[112] = render_flashlight_jpeg(True, stock_slot_capacity(stock, 112))

    # Glossy Y2K Waterdrop / Bubble Pop screen-touch sound (res_114, exact 1,932 B WAV)
    theme_entries[114] = render_res_114_touch_sound()

    # Boot & Shutdown Splash (res_127..128)
    theme_entries[127] = render_splash_jpeg(True, stock_slot_capacity(stock, 127))
    theme_entries[128] = render_splash_jpeg(False, stock_slot_capacity(stock, 128))

    # Landscape Notes, Countdown Timer BG (res_133), Date Picker, & 6 Seam-Matched Hourglass Frames (res_135..140)
    theme_entries[131] = render_notes_landscape(stock_slot_capacity(stock, 131))
    timer_bmp, timer_surf = render_timer_bg_surface()
    assert len(timer_bmp) == stock_slot_capacity(stock, 133)
    theme_entries[133] = timer_bmp
    theme_entries[134] = render_picker_overlay("-   -", stock_slot_capacity(stock, 134))

    for i, rid in enumerate(range(135, 141)):
        hbmp = render_hourglass_bmp(i, timer_surf)
        assert len(hbmp) == stock_slot_capacity(stock, rid)
        theme_entries[rid] = hbmp
    cairo.cairo_surface_destroy(timer_surf)

    # 11 Iconic Light Glossy Pink Y2K Wallpapers (res_141..151)
    wp_names = [
        "Chrome Starburst & CD", "Glossy Aqua Bubbles", "Strawberry Gingham",
        "Harajuku Candy Ribbons", "Cyber Wireframe Globe", "McBling Quilted Crown",
        "Pop-Star Disco Mirror", "Y2K Checkerboard Beats", "Liquid Chrome Waves",
        "Tropical Hibiscus Surf", "2000s Charm Bracelet",
    ]
    for i, rid in enumerate(range(141, 152)):
        theme_entries[rid] = render_iconic_y2k_wallpaper(i, stock_slot_capacity(stock, rid))
        print(f"  Wallpaper res_{rid:03d} [{wp_names[i]}]: {len(theme_entries[rid]):,} / {stock_slot_capacity(stock, rid):,} B")

    # Binary NV21 Game & Paint Sprite Packs (52 sprites) + res_121 OS UI Atlas (71 icons)
    theme_entries[36] = render_res_036_breakout()
    theme_entries[41] = render_res_041_plane()
    theme_entries[44] = render_res_044_sokoban()
    theme_entries[47] = render_res_047_tetris()
    theme_entries[121] = render_res_121_ui_atlas(stock, theme_entries[125])
    theme_entries[122] = render_res_122_paint_stickers(stock)
    theme_entries[123] = render_res_123_pencil()
    theme_entries[124] = render_res_124_eraser()
    print("  Rendered all 52 NV21 Game/Paint sprites + res_121 OS UI Atlas (71 icons)!")

    # Time Picker (res_152)
    theme_entries[152] = render_picker_overlay(":", stock_slot_capacity(stock, 152))

    # 10 Glossy Pink Battery Charging Frames (res_154..163)
    for i, rid in enumerate(range(154, 164)):
        theme_entries[rid] = render_battery_frame(i, stock_slot_capacity(stock, rid))

    # USB Connected & PC Webcam (res_164..165)
    theme_entries[164] = render_icon_screen_jpeg("plug", "Connected", "USB & Charging", stock_slot_capacity(stock, 164))
    theme_entries[165] = render_icon_screen_jpeg("video_camera", "PC Camera", "Webcam Mode", stock_slot_capacity(stock, 165))

    # Write system_theme.zip
    with ZipFile(THEME_ZIP, "w", compression=ZIP_DEFLATED) as zf:
        for rid in sorted(theme_entries):
            data = theme_entries[rid]
            cap = stock_slot_capacity(stock, rid)
            assert 0 < len(data) <= cap, f"res_{rid:03d} ({len(data)} B) exceeds slot ({cap} B)"
            zf.writestr(f"{rid:03d}.bin", data)
    print(f"Wrote {THEME_ZIP} ({len(theme_entries)} themed ROM resources, ALL within exact slot budgets!)")


if __name__ == "__main__":
    main()

"""A fixed Denver renderer for a 2-bit, host-supplied bitmap."""
import struct

from denver_graphics_test import OR1K, STRIDE, Y_BYTES, yuv
from denver_ram_hello_trial import PAYLOAD_SIZE, SCRATCH_ADDR

WIDTH, HEIGHT, SCALE = 44, 36, 4
LEFT, TOP = 32, 88
PIXEL_BYTES = WIDTH * HEIGHT // 4
RESULT = PAYLOAD_SIZE - 8
MARKER = b'LYR1'
PALETTE = ((0, 0, 0), (255, 255, 255), (0, 220, 255), (255, 100, 40))
ALLOC, FILL, PRESENT = 0x0201E3E4, 0x0201F30C, 0x0201F3B8
# Both addresses alternate in the hardware-tested live input captures.
BUFFERS = (0x020B1FC0, 0x020CFFC0)


def pack_pixels(pixels):
    if len(pixels) != WIDTH * HEIGHT or any(not 0 <= p < 4 for p in pixels):
        raise ValueError('Expected one palette index per pixel')
    return bytes(sum(pixels[i + j] << (2 * j) for j in range(4))
                 for i in range(0, len(pixels), 4))


def build(pixels, swap_uv=False):
    packed = pack_pixels(pixels)
    a = OR1K(SCRATCH_ADDR)

    def load(register, value):
        a.movhi(register, value >> 16)
        a.ori(register, register, value & 0xffff)

    saved = (2, 9, 14, 18)
    stack = 4 * len(saved)
    a.addi(1, 1, -stack)
    for i, reg in enumerate(saved):
        a.sw(reg, 1, 4 * i)
    a.addi(3, 0, 1)
    a.jal(ALLOC)
    a.ori(14, 11, 0)
    load(3, BUFFERS[0])
    a.emit((0x39 << 26) | (14 << 16) | (3 << 11))  # l.sfeq r14,r3
    a.bf('draw')
    load(3, BUFFERS[1])
    a.emit((0x39 << 26) | (1 << 21) | (14 << 16) | (3 << 11))  # l.sfne r14,r3
    a.bf('done')

    a.label('draw')
    load(3, 0x0209E060)
    a.sw(14, 3)
    a.ori(3, 14, 0)
    a.addi(4, 0, 0)
    a.ori(5, 0, 0x8080)
    a.jal(FILL)
    # All per-frame data is contiguous immediately after the immutable code.
    palette_load = a.pc - SCRATCH_ADDR
    load(18, 0)
    a.addi(8, 18, 32)
    a.addi(3, 14, TOP * STRIDE + LEFT)
    load(4, Y_BYTES + TOP // 2 * STRIDE + LEFT)
    a.add(4, 14, 4)
    a.addi(2, 0, HEIGHT)
    a.label('row')
    a.addi(7, 0, WIDTH // 4)
    a.label('byte')
    a.lbz(5, 8)
    a.addi(8, 8, 1)
    a.addi(6, 0, 4)
    a.label('pixel')
    # The low 2 bits select one pair of pre-expanded Y and UV words.
    a.emit((0x29 << 26) | (11 << 21) | (5 << 16) | 3)  # l.andi r11,r5,3
    a.emit((0x2e << 26) | (11 << 21) | (11 << 16) | 3)  # l.slli r11,r11,3
    a.add(11, 18, 11)
    a.lwz(12, 11)
    for row in range(SCALE):
        a.sw(12, 3, row * STRIDE)
    a.lwz(12, 11, 4)
    for row in range(SCALE // 2):
        a.sw(12, 4, row * STRIDE)
    a.addi(3, 3, SCALE)
    a.addi(4, 4, SCALE)
    a.emit((0x2e << 26) | (5 << 21) | (5 << 16) | 0x42)  # l.srli r5,r5,2
    a.addi(6, 6, -1)
    a.sfnei(6, 0)
    a.bf('pixel')
    a.addi(7, 7, -1)
    a.sfnei(7, 0)
    a.bf('byte')
    a.addi(3, 3, SCALE * (STRIDE - WIDTH))
    a.addi(4, 4, SCALE // 2 * STRIDE - SCALE * WIDTH)
    a.addi(2, 2, -1)
    a.sfnei(2, 0)
    a.bf('row')
    a.jal(PRESENT)

    a.label('done')
    load(3, SCRATCH_ADDR)
    load(4, int.from_bytes(MARKER, 'little'))
    a.sw(14, 3, RESULT + 4)
    a.sw(4, 3, RESULT)
    for i, reg in enumerate(saved):
        a.lwz(reg, 1, 4 * i)
    a.addi(1, 1, stack)
    a.jr(9)

    code = a.assemble()
    if len(code) + 32 + PIXEL_BYTES > RESULT:
        raise RuntimeError(f'Renderer and bitmap exceed scratch ({len(code)} + 32 + {PIXEL_BYTES} > {RESULT})')
    palette_address = SCRATCH_ADDR + len(code)
    struct.pack_into('<II', code, palette_load,
                     (6 << 26) | (18 << 21) | (palette_address >> 16),
                     (0x2a << 26) | (18 << 21) | (18 << 16) | (palette_address & 0xffff))
    palette = bytearray()
    for color in PALETTE:
        y, u, v = yuv(color)
        if swap_uv:
            u, v = v, u
        palette.extend(bytes((y,) * 4 + (u, v) * 2))
    return bytes(code), bytes(palette) + packed + bytes(PAYLOAD_SIZE - len(code) - 32 - len(packed))

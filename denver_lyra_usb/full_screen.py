"""Full-size host LVGL frames for the Denver's two known stock display buffers."""
import ctypes
import hashlib
from pathlib import Path
import struct
import time

import bitmap
from denver_graphics_test import OR1K, STRIDE, Y_BYTES
from denver_ram_hello_trial import MAX_CHUNK, PAYLOAD_SIZE, SCRATCH_ADDR, WRITE_HELPER, TrialCam, read_mem
from denver_usb_ram_readonly_probe import check_csw
from payload import MAGIC, RESULT_OFF

WIDTH, HEIGHT = 240, 320
FRAME_BYTES = STRIDE * (HEIGHT + HEIGHT // 2)
CONTEXT = 0x0209E060
CONTROL = bitmap.RESULT - 8
NATIVE_ARGS = 464
MP3_PUMP_OFFSET = 324
assert FRAME_BYTES == bitmap.BUFFERS[1] - bitmap.BUFFERS[0] == 0x1e000


class Portrait:
    def __init__(self):
        lib_path = Path(__file__).with_name('liblyra_portrait.dylib')
        self.lib = ctypes.CDLL(str(lib_path))
        self.lib.lyra_portrait_init.argtypes = []
        self.lib.lyra_portrait_init.restype = ctypes.c_bool
        self.lib.lyra_portrait_frame.argtypes = [ctypes.c_bool, ctypes.POINTER(ctypes.c_uint16)]
        self.lib.lyra_portrait_frame.restype = None
        self.lib.lyra_portrait_play_hit.argtypes = [ctypes.c_int, ctypes.c_int]
        self.lib.lyra_portrait_play_hit.restype = ctypes.c_bool
        if not self.lib.lyra_portrait_init():
            raise RuntimeError('Could not initialize the 240×320 LVGL display')

    def image(self, playing):
        from PIL import Image

        pixels = (ctypes.c_uint16 * (WIDTH * HEIGHT))()
        self.lib.lyra_portrait_frame(playing, pixels)
        rgb = bytes(component for p in pixels for component in
                    (((p >> 11) & 31) * 255 // 31, ((p >> 5) & 63) * 255 // 63, (p & 31) * 255 // 31))
        return Image.frombytes('RGB', (WIDTH, HEIGHT), rgb)

    def play_hit(self, x, y):
        return self.lib.lyra_portrait_play_hit(x, y)


def to_frame(image, swap_uv):
    """BT.601 studio-range Y plus interleaved, box-averaged 4:2:0 chroma."""
    from PIL import Image

    if image.size != (WIDTH, HEIGHT) or image.mode != 'RGB':
        raise ValueError('Expected a 240×320 RGB LVGL frame')
    y, cb, cr = image.convert('YCbCr').split()
    y = y.point([16 + round(219 * i / 255) for i in range(256)]).tobytes()
    chroma_scale = [16 + round(224 * i / 255) for i in range(256)]
    planes = (cr, cb) if swap_uv else (cb, cr)
    u, v = (channel.resize((WIDTH // 2, HEIGHT // 2), Image.Resampling.BOX)
            .point(chroma_scale).tobytes() for channel in planes)
    frame = bytearray([16]) * Y_BYTES + bytearray([128]) * (FRAME_BYTES - Y_BYTES)
    for row in range(HEIGHT):
        start = row * WIDTH
        frame[row * STRIDE:row * STRIDE + WIDTH] = y[start:start + WIDTH]
    for row in range(HEIGHT // 2):
        start = row * (WIDTH // 2)
        end = start + WIDTH // 2
        address = Y_BYTES + row * STRIDE
        frame[address:address + WIDTH:2] = u[start:end]
        frame[address + 1:address + WIDTH:2] = v[start:end]
    return bytes(frame)


def build_code(native_audio=False, native_mp3=False):
    a = OR1K(SCRATCH_ADDR)

    def load(reg, value):
        a.movhi(reg, value >> 16)
        a.ori(reg, reg, value & 65535)

    def compare(left, right, unequal=False):
        a.emit((0x39 << 26) | (int(unequal) << 21) | (left << 16) | (right << 11))

    a.addi(1, 1, -8)
    a.sw(9, 1)
    a.sw(14, 1, 4)
    load(3, SCRATCH_ADDR)
    if native_audio:
        a.lwz(6, 3, NATIVE_ARGS)
        a.sfnei(6, 0)
        a.bf('native')
    a.lwz(4, 3, CONTROL)
    a.sfeqi(4, 1)
    a.bf('submit')
    a.addi(3, 0, 1)
    a.jal(bitmap.ALLOC)
    a.ori(14, 11, 0)
    load(3, bitmap.BUFFERS[0])
    compare(14, 3)
    a.bf('claim')
    load(3, bitmap.BUFFERS[1])
    compare(14, 3, unequal=True)
    a.bf('reject')
    a.label('claim')
    load(3, CONTEXT)
    a.sw(14, 3)
    a.j('done')

    a.label('submit')
    a.lwz(14, 3, CONTROL + 4)
    load(3, CONTEXT)
    a.lwz(4, 3)
    compare(14, 4, unequal=True)
    a.bf('reject')
    load(3, bitmap.BUFFERS[0])
    compare(14, 3)
    a.bf('present')
    load(3, bitmap.BUFFERS[1])
    compare(14, 3, unequal=True)
    a.bf('reject')
    a.label('present')
    a.jal(bitmap.PRESENT)
    a.j('done')
    a.label('reject')
    a.addi(14, 0, 0)

    a.label('done')
    load(3, SCRATCH_ADDR)
    load(4, int.from_bytes(bitmap.MARKER, 'little'))
    a.sw(14, 3, bitmap.RESULT + 4)
    a.sw(4, 3, bitmap.RESULT)
    if native_audio:
        a.j('return')
        a.label('native')
        a.sw(0, 3, NATIVE_ARGS)
        a.lwz(4, 3, NATIVE_ARGS + 8)
        a.lwz(5, 3, NATIVE_ARGS + 12)
        a.lwz(3, 3, NATIVE_ARGS + 4)
        a.emit((0x12 << 26) | (6 << 11))  # l.jalr r6
        a.emit(0x15000000)
        load(3, SCRATCH_ADDR)
        load(4, int.from_bytes(MAGIC, 'little'))
        a.sw(11, 3, RESULT_OFF + 4)
        a.sw(4, 3, RESULT_OFF)
        a.label('return')
    a.lwz(9, 1)
    a.lwz(14, 1, 4)
    a.addi(1, 1, 8)
    a.jr(9)
    if native_mp3:
        from stock_mp3 import ENTRIES, QUEUE_DEPTH
        from system_usb_probe import SYMBOLS

        if not native_audio or a.pc > SCRATCH_ADDR + MP3_PUMP_OFFSET:
            raise RuntimeError('MP3 pump overlaps the resident dispatcher')
        while a.pc < SCRATCH_ADDR + MP3_PUMP_OFFSET:
            a.emit(0x15000000)
        a.addi(1, 1, -8)
        a.sw(9, 1)
        a.sw(14, 1, 4)
        a.jal(SYMBOLS['audio_status'])
        a.sfnei(11, 1)
        a.addi(11, 0, 2)
        a.bf('pump_return')
        a.addi(14, 0, 3)
        a.label('pump')
        a.jal(ENTRIES['mp3_service'])
        a.sfeqi(11, 2)
        a.bf('pump_return')
        load(3, QUEUE_DEPTH)
        a.emit((0x25 << 26) | (4 << 21) | (3 << 16))  # l.lhz r4,0(r3)
        a.emit((0x2F << 26) | (3 << 21) | (4 << 16) | 6)  # l.sfgeui r4,6
        a.bf('pump_return')
        a.addi(14, 14, -1)
        a.sfnei(14, 0)
        a.bf('pump')
        a.label('pump_return')
        a.lwz(9, 1)
        a.lwz(14, 1, 4)
        a.addi(1, 1, 8)
        a.jr(9)
    code = bytes(a.assemble())
    if len(code) > (NATIVE_ARGS if native_audio else CONTROL):
        raise RuntimeError('Display code overlaps its control block')
    return code.ljust(PAYLOAD_SIZE, b'\x00')


class FrameCam(TrialCam):
    def write_buffer(self, address, data):
        if not (0x02000000 <= address < 0x02400000 and address + len(data) <= 0x02400000):
            raise ValueError('Buffer address must be within 32MB SDRAM')
        for off in range(0, len(data), MAX_CHUNK):
            chunk = data[off:off + MAX_CHUNK]
            cdb = b'\xcd' + struct.pack('<III', WRITE_HELPER, address + off, 0xffffffff) + b'\xff\xff\xff'
            self.tag += 1
            cbw = struct.pack('<IIIBBB', 0x43425355, self.tag, len(chunk), 0, 0, 16) + cdb
            if self.dev.write(self.ep_out, cbw, timeout=5000) != len(cbw):
                raise RuntimeError('Short buffer command write')
            if self.dev.write(self.ep_out, chunk, timeout=5000) != len(chunk):
                raise RuntimeError('Short buffer data write')
            check_csw(bytes(self.dev.read(self.ep_in, 13, timeout=5000)), self.tag, len(chunk))

    def upload_frame(self, address, data, journal, service_audio=None):
        if address not in bitmap.BUFFERS or len(data) != FRAME_BYTES:
            raise ValueError('Expected one whole frame in an allowlisted stock display buffer')
        if read_mem(self, CONTEXT, 4) != struct.pack('<I', address):
            raise RuntimeError('Stock graphics context changed before framebuffer upload')
        started = time.monotonic()
        for off in range(0, len(data), MAX_CHUNK):
            chunk = data[off:off + MAX_CHUNK]
            if off % 8192 == 0:
                if service_audio is not None:
                    service_audio()
                journal.stage = f'framebuffer-write-offset-{off}'
                if read_mem(self, CONTEXT, 4) != struct.pack('<I', address):
                    raise RuntimeError('Stock graphics context changed during framebuffer upload')
            cdb = b'\xcd' + struct.pack('<III', WRITE_HELPER, address + off, 0xffffffff) + b'\xff\xff\xff'
            self.tag += 1
            cbw = struct.pack('<IIIBBB', 0x43425355, self.tag, len(chunk), 0, 0, 16) + cdb
            if self.dev.write(self.ep_out, cbw, timeout=5000) != len(cbw):
                raise RuntimeError('Short framebuffer command write')
            if self.dev.write(self.ep_out, chunk, timeout=5000) != len(chunk):
                raise RuntimeError('Short framebuffer data write')
            check_csw(bytes(self.dev.read(self.ep_in, 13, timeout=5000)), self.tag, len(chunk))
        journal.begin('read-back-full-framebuffer')
        if service_audio is None:
            actual = read_mem(self, address, len(data))
        else:
            actual = bytearray()
            for off in range(0, len(data), 8192):
                service_audio()
                actual.extend(read_mem(self, address + off, min(8192, len(data) - off)))
        journal.record('framebuffer_transfer', address=hex(address), bytes=len(data), matched=actual == data,
                       expected_sha256=hashlib.sha256(data).hexdigest(),
                       readback_sha256=hashlib.sha256(actual).hexdigest(),
                       duration_ms=round((time.monotonic() - started) * 1000, 1))
        if actual != data:
            raise RuntimeError('Full framebuffer readback mismatch')

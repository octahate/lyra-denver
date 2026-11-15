"""Position-independent OpenRISC SD/PCM player for the Denver's stock firmware."""
import struct

from run import ROOT
from denver_graphics_test import OR1K
from payload import KEY, TOUCH
from sd_audio import CALLBACK_ADDR, RATE
from system_usb_probe import SYMBOLS, load32

IMAGE_BYTES = 2048
STATE = 1792
BLOCK = 16384
RING = 4
ALLOCATION = IMAGE_BYTES + RING * BLOCK
MARKER = b'DPL1'
START, STEP, STOP = range(3)
PLAYING, COMPLETE, IO_ERROR, STOPPED, UNDERRUN = range(1, 6)
ST_MARKER, SLOT, LEFT, READY, QUEUED, STATUS, RELOADS, ENDS, MISSED, GAIN, LAST_KEY, LAST_SIGNED, READ_ERROR = (
    range(0, 52, 4)
)
LENGTHS = 64
DCACHE, ICACHE = 0x02039BD4, 0x02039B58
DMA_RELOAD, DMA_STOP = 0x02045648, 0x0203E4AC


def build_player():
    a = OR1K(0)
    registers = (9, 14, 18, 20, 22, 24)

    def prologue():
        a.addi(1, 1, -24)
        for i, reg in enumerate(registers):
            a.sw(reg, 1, i * 4)

    def epilogue():
        for i, reg in enumerate(registers):
            a.lwz(reg, 1, i * 4)
        a.addi(1, 1, 24)
        a.jr(9)

    def call(address):
        load32(a, 12, SYMBOLS[address] if isinstance(address, str) else address)
        a.emit((0x12 << 26) | (12 << 11))  # l.jalr r12
        a.emit(0x15000000)

    def andi(dest, reg, value):
        a.emit((0x29 << 26) | (dest << 21) | (reg << 16) | value)

    def shift(dest, reg, count):
        a.emit((0x2e << 26) | (dest << 21) | (reg << 16) | count)

    def compare(left, right, condition):
        a.emit((0x39 << 26) | (condition << 21) | (left << 16) | (right << 11))

    def subtract(dest, left, right):
        a.emit((0x38 << 26) | (dest << 21) | (left << 16) | (right << 11) | 2)

    def increment(offset):
        a.lwz(8, 18, offset)
        a.addi(8, 8, 1)
        a.sw(8, 18, offset)

    def buffer_and_length(index):
        # r4 becomes the PCM buffer, r7 the corresponding length word.
        andi(8, index, RING - 1)
        shift(4, 8, 14)
        a.add(4, 14, 4)
        a.addi(4, 4, IMAGE_BYTES)
        shift(7, 8, 2)
        a.add(7, 18, 7)

    prologue()
    a.ori(14, 4, 0)
    a.addi(18, 14, STATE)
    a.sfeqi(3, START)
    a.bf('start')
    a.sfeqi(3, STOP)
    a.bf('stop')
    a.sfnei(3, STEP)
    a.bf('return')
    a.lwz(6, 18, STATUS)
    a.sfnei(6, PLAYING)
    a.bf('return')
    load32(a, 3, TOUCH)
    a.lwz(3, 3, 28)
    a.sfeqi(3, 4)
    a.bf('stop')
    a.jal('rockers')
    a.lwz(6, 18, LEFT)
    a.sfeqi(6, 0)
    a.bf('return')
    a.lwz(6, 18, QUEUED)
    a.addi(6, 6, RING - 2)
    a.lwz(7, 18, READY)
    compare(7, 6, 3)  # ready >= queued + 2: keep two DMA-owned slots untouched
    a.bf('return')
    a.jal('fill')
    a.j('return')

    a.label('start')
    load32(a, 6, int.from_bytes(MARKER, 'little'))
    a.sw(6, 18, ST_MARKER)
    for i, offset in enumerate((SLOT, LEFT, GAIN)):
        a.lwz(6, 5, i * 4)
        a.sw(6, 18, offset)
    load32(a, 3, KEY)
    a.lwz(6, 3, 8)
    a.sw(6, 18, LAST_KEY)
    a.lwz(6, 3, 4)
    a.sw(6, 18, LAST_SIGNED)
    a.addi(24, 0, RING)
    a.label('prefill')
    a.jal('fill')
    a.sfnei(11, 0)
    a.bf('return')
    a.addi(24, 24, -1)
    a.sfnei(24, 0)
    a.bf('prefill')

    # Patched after the ISR entry offset is known.
    callback_instruction = a.pc
    a.addi(3, 14, 0)
    call('audio_set_cb')
    a.sfnei(11, 0)
    a.bf('fail')
    a.lwz(3, 18, GAIN)
    call('audio_set_vol')
    a.sfnei(11, 0)
    a.bf('fail')
    a.addi(3, 0, RATE)
    a.addi(4, 14, IMAGE_BYTES)
    a.lwz(5, 18, LENGTHS)
    a.addi(6, 0, 1)
    a.sw(6, 18, QUEUED)
    a.sw(6, 18, STATUS)
    call('audio_play_start')
    a.sfeqi(11, 0)
    a.bf('return')
    a.label('fail')
    a.sw(11, 18, READ_ERROR)
    a.addi(6, 0, IO_ERROR)
    a.sw(6, 18, STATUS)
    a.j('return')

    a.label('stop')
    call('audio_play_stop')
    a.lwz(6, 18, STATUS)
    a.sfnei(6, PLAYING)
    a.bf('return')
    a.addi(6, 0, STOPPED)
    a.sw(6, 18, STATUS)
    a.label('return')
    a.lwz(11, 18, STATUS)
    epilogue()

    a.label('fill')
    a.addi(1, 1, -8)
    a.sw(9, 1)
    a.lwz(20, 18, LEFT)
    a.addi(6, 0, BLOCK)
    compare(20, 6, 5)  # remaining <= block
    a.bf('fill-count')
    a.ori(20, 6, 0)
    a.label('fill-count')
    a.lwz(22, 18, READY)
    buffer_and_length(22)
    a.lwz(3, 18, SLOT)
    a.ori(5, 20, 0)
    call('sd_read')
    compare(11, 20, 1)
    a.bf('fill-failed')
    buffer_and_length(22)
    a.ori(3, 4, 0)
    a.ori(4, 20, 0)
    call(DCACHE)
    buffer_and_length(22)
    a.sw(20, 7, LENGTHS)
    a.addi(22, 22, 1)
    a.sw(22, 18, READY)
    a.lwz(6, 18, LEFT)
    subtract(6, 6, 20)
    a.sw(6, 18, LEFT)
    a.addi(11, 0, 0)
    a.j('fill-return')
    a.label('fill-failed')
    a.sw(11, 18, READ_ERROR)
    a.addi(11, 0, IO_ERROR)
    a.sw(11, 18, STATUS)
    a.label('fill-return')
    a.lwz(9, 1)
    a.addi(1, 1, 8)
    a.jr(9)

    a.label('rockers')
    a.addi(1, 1, -8)
    a.sw(9, 1)
    load32(a, 3, KEY)
    a.lwz(4, 3, 8)
    a.lwz(5, 3, 4)
    a.lwz(6, 18, LAST_KEY)
    a.lwz(7, 18, LAST_SIGNED)
    a.sw(4, 18, LAST_KEY)
    a.sw(5, 18, LAST_SIGNED)
    compare(4, 6, 1)
    a.bf('rocker-action')
    a.sfeqi(5, 1)
    a.bf('rocker-pulse')
    a.sfnei(5, -1)
    a.bf('rocker-return')
    a.label('rocker-pulse')
    a.sfeqi(7, 1)
    a.bf('rocker-return')
    a.sfeqi(7, -1)
    a.bf('rocker-return')
    a.label('rocker-action')
    a.lwz(3, 18, GAIN)
    a.sfeqi(4, 35)
    a.bf('rocker-up')
    a.sfnei(4, 34)
    a.bf('rocker-return')
    a.addi(3, 3, -5)
    a.sfeqi(3, 0)
    a.bf('rocker-set')
    a.emit((0x2f << 26) | (12 << 21) | (3 << 16))  # l.sfltsi r3,0
    a.bf('rocker-zero')
    a.j('rocker-set')
    a.label('rocker-zero')
    a.addi(3, 0, 0)
    a.j('rocker-set')
    a.label('rocker-up')
    a.addi(3, 3, 5)
    a.emit((0x2f << 26) | (2 << 21) | (3 << 16) | 45)  # l.sfgtui r3,45
    a.bf('rocker-cap')
    a.j('rocker-set')
    a.label('rocker-cap')
    a.addi(3, 0, 45)
    a.label('rocker-set')
    a.sw(3, 18, GAIN)
    call('audio_set_vol')
    a.label('rocker-return')
    a.lwz(9, 1)
    a.addi(1, 1, 8)
    a.jr(9)

    a.label('irq')
    prologue()
    # The stock dispatcher calls this exact pointer. Recover the load address from it.
    load32(a, 14, CALLBACK_ADDR)
    a.lwz(14, 14)
    a.addi(14, 14, -a.labels['irq'])
    a.addi(18, 14, STATE)
    andi(4, 3, 2)
    a.sfeqi(4, 0)
    a.bf('irq-end')
    increment(RELOADS)
    a.lwz(20, 18, QUEUED)
    a.lwz(6, 18, READY)
    compare(20, 6, 3)
    a.bf('irq-empty')
    buffer_and_length(20)
    a.ori(3, 4, 0)
    a.lwz(4, 7, LENGTHS)
    call(DMA_RELOAD)
    a.addi(20, 20, 1)
    a.sw(20, 18, QUEUED)
    a.j('irq-return')
    a.label('irq-empty')
    a.lwz(6, 18, LEFT)
    a.sfeqi(6, 0)
    a.bf('irq-return')
    increment(MISSED)
    a.j('irq-return')
    a.label('irq-end')
    andi(4, 3, 4)
    a.sfeqi(4, 0)
    a.bf('irq-return')
    increment(ENDS)
    call(DMA_STOP)
    a.lwz(6, 18, STATUS)
    a.sfnei(6, PLAYING)
    a.bf('irq-return')
    a.lwz(6, 18, LEFT)
    a.sfnei(6, 0)
    a.bf('irq-underrun')
    a.lwz(6, 18, MISSED)
    a.sfnei(6, 0)
    a.bf('irq-underrun')
    a.lwz(6, 18, READY)
    a.lwz(7, 18, QUEUED)
    compare(6, 7, 1)
    a.bf('irq-underrun')
    a.addi(6, 0, COMPLETE)
    a.j('irq-status')
    a.label('irq-underrun')
    a.addi(6, 0, UNDERRUN)
    a.label('irq-status')
    a.sw(6, 18, STATUS)
    a.label('irq-return')
    epilogue()

    code = a.assemble()
    irq = a.labels['irq']
    struct.pack_into('<I', code, callback_instruction, (0x27 << 26) | (3 << 21) | (14 << 16) | irq)
    if len(code) <= 792 or len(code) > STATE or IMAGE_BYTES % 64:
        raise RuntimeError('Unexpected native player code or data layout')
    return bytes(code).ljust(IMAGE_BYTES, b'\0'), {'code_bytes': len(code), 'irq_offset': irq}


if __name__ == '__main__':
    program, info = build_player()
    (ROOT / 'DPLAY.BIN').write_bytes(program)
    print(info)

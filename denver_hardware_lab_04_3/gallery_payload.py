#!/usr/bin/env python3
"""RAM-only 1-bit SD-photo gallery renderer; no native camera or file calls.

The host pre-decodes an existing SD image using Pillow *before* USB detach.
No JPEG parsing runs on camera; no SD writes or camera sensor side effects.
"""
from __future__ import annotations
import hashlib, struct
from io import BytesIO
from denver_graphics_test import OR1K, STRIDE
from denver_ram_hello_trial import SCRATCH_ADDR, PAYLOAD_SIZE

THUMB_W, THUMB_H = 48, 64
THUMB_LEN = THUMB_W*THUMB_H//8
RESULT_OFF = 0x310
MAGIC = b'GAL1'
ALLOC, FILL, PRESENT = 0x0201E3E4, 0x0201F30C, 0x0201F3B8


def image_to_bits(data: bytes) -> bytes:
    """Dither real image bytes to 48x64 packed MSB-first 1-bit pixels."""
    from PIL import Image, ImageOps
    with Image.open(BytesIO(data)) as im:
        im = ImageOps.exif_transpose(im)
        im.thumbnail((THUMB_W, THUMB_H-9))
        bg=Image.new('RGB',(THUMB_W,THUMB_H),'black')
        if im.mode in ('RGBA','LA'):
            bg.paste(im,((THUMB_W-im.width)//2,(THUMB_H-9-im.height)//2),im.convert('RGBA'))
        else:
            bg.paste(im.convert('RGB'),((THUMB_W-im.width)//2,(THUMB_H-9-im.height)//2))
        bw=bg.convert('L').convert('1')
        # Three recognizable navigation glyphs near the bottom of the preview.
        # Touch targets remain the screen's bottom thirds: PREV / NEXT / BACK.
        from PIL import ImageDraw
        d=ImageDraw.Draw(bw)
        d.line((10,58,6,61,10,63),fill=1,width=1)
        d.line((22,58,26,62),fill=1,width=1)
        d.line((26,58,22,62),fill=1,width=1)
        d.line((38,58,42,61,38,63),fill=1,width=1)
        packed=bw.tobytes()
        assert len(packed)==THUMB_LEN
        return packed


def make_gallery_payload(bits: bytes):
    if len(bits)!=THUMB_LEN:raise ValueError(f'Need {THUMB_LEN} image bytes')
    a=OR1K(SCRATCH_ADDR)
    a.andi=lambda d,s,i:a.emit((0x29<<26)|(d<<21)|(s<<16)|(i&0xffff))
    a.slli=lambda d,s,i:a.emit((0x2e<<26)|(d<<21)|(s<<16)|(i&63))
    saved=[2,3,4,6,8,9,14,18,20,22,24,26,28,30]
    stack=len(saved)*4
    a.addi(1,1,-stack)
    for j,r in enumerate(saved):a.sw(r,1,4*j)
    a.addi(3,0,1);a.jal(ALLOC)
    a.ori(14,11,0);a.sfeqi(14,0);a.bf('done')
    a.movhi(3,0x0209);a.ori(3,3,0xe060);a.sw(14,3)
    a.ori(3,14,0);a.addi(4,0,0);a.ori(5,0,0x8080);a.jal(FILL)
    ptr_hi=a.pc;a.movhi(18,0);ptr_lo=a.pc;a.ori(18,18,0)
    # 144x192 pixels centered: x48..191, y48..239
    a.movhi(3,(48*STRIDE+48)>>16);a.ori(3,3,(48*STRIDE+48)&65535)
    a.add(20,14,3)
    a.addi(8,0,235)
    a.addi(22,0,THUMB_H)
    a.label('row')
    a.ori(28,20,0)
    a.addi(26,0,THUMB_W//8)
    a.label('byte')
    a.lbz(3,18);a.addi(18,18,1)
    a.addi(30,0,8)
    a.label('bit')
    a.andi(4,3,128)
    a.sfeqi(4,0);a.bf('skip')
    for dy in range(3):
        for dx in range(3): a.sb(8,28,dy*STRIDE+dx)
    a.label('skip')
    a.addi(28,28,3);a.slli(3,3,1)
    a.addi(30,30,-1);a.sfnei(30,0);a.bf('bit')
    a.addi(26,26,-1);a.sfnei(26,0);a.bf('byte')
    a.addi(20,20,3*STRIDE)
    a.addi(22,22,-1);a.sfnei(22,0);a.bf('row')
    a.jal(PRESENT)
    a.label('done')
    a.movhi(3,SCRATCH_ADDR>>16);a.ori(3,3,SCRATCH_ADDR&0xffff)
    marker=int.from_bytes(MAGIC,'little')
    a.movhi(4,marker>>16);a.ori(4,4,marker&65535)
    a.sw(4,3,RESULT_OFF);a.sw(14,3,RESULT_OFF+4)
    for j,r in enumerate(saved):a.lwz(r,1,4*j)
    a.addi(1,1,stack);a.jr(9)
    code=a.assemble()
    thumb_off=(len(code)+3)&~3
    if thumb_off+THUMB_LEN>RESULT_OFF:
        raise ValueError(f'Gallery code {len(code)} + data {THUMB_LEN} does not fit 792 bytes')
    ptr=SCRATCH_ADDR+thumb_off
    struct.pack_into('<I',code,ptr_hi-SCRATCH_ADDR,(6<<26)|(18<<21)|(ptr>>16))
    struct.pack_into('<I',code,ptr_lo-SCRATCH_ADDR,(0x2A<<26)|(18<<21)|(18<<16)|(ptr&65535))
    result=bytearray(PAYLOAD_SIZE)
    result[:len(code)]=code
    result[thumb_off:thumb_off+THUMB_LEN]=bits
    return bytes(result), {'code_bytes':len(code),'thumb_offset':thumb_off,
                          'thumb_bytes':THUMB_LEN,'result_offset':RESULT_OFF,
                          'sha256':hashlib.sha256(result).hexdigest(),
                          'mode':'read-only host SD image thumbnail',
                          'camera_capture':False, 'firmware_calls':list(map(hex,(ALLOC,FILL,PRESENT)))}

if __name__=='__main__':
    print(make_gallery_payload(bytes([0xAA]*THUMB_LEN))[1])

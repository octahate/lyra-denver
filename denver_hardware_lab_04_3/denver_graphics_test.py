#!/usr/bin/env python3
"""Denver KMP-284RO USB RAM graphics experiment, launched from Terminal.

Default command:  sudo .venv/bin/python3 denver_graphics_test.py --run
Use --preview to verify/preview the generated payload without USB commands.

This uses the exact previously working RAM-only loader's device/profile guards.
It cannot install firmware and does not create DestBin.bin. However, executing
RAM code is experimental and can freeze/crash the running device.
"""
from __future__ import annotations
import argparse
import hashlib
import json
import struct
import sys
from datetime import datetime, timezone
from pathlib import Path

from denver_usb_ram_readonly_probe import (
    STOCK_HASH, STOCK_BYTES, RAM_BASE, FLASH_BIAS, FUNCTIONS,
    choose_device, memory_read_cdb,
)
from denver_ram_hello_trial import (
    SCRATCH_ADDR, SCRATCH_OFFSET, PAYLOAD_SIZE, MAX_CHUNK,
    TrialCam, read_mem, verify_runtime,
)

HERE = Path(__file__).resolve().parent
STOCK = HERE.parent / 'denver-kmp284-flash-pass1.bin'
TITLE = 'DENVER'
SCREEN_W, SCREEN_H, STRIDE = 240, 320, 256
Y_BYTES = STRIDE * SCREEN_H  # Stock black-fill routine uses 0x14000 bytes.
C_BYTES = STRIDE * (SCREEN_H // 2)
COLORS = [
    ('RED', (236, 73, 85)), ('GREEN', (71, 210, 101)),
    ('BLUE', (75, 137, 246)), ('YELLOW', (244, 215, 60)),
    ('PURPLE', (189, 101, 221)), ('CYAN', (65, 224, 234)),
    ('WHITE', (246, 246, 246)), ('GRAY', (129, 129, 129)),
]
GLYPHS = {
    'D': ['11110','10001','10001','10001','10001','10001','11110'],
    'E': ['11111','10000','10000','11110','10000','10000','11111'],
    'N': ['10001','11001','10101','10011','10001','10001','10001'],
    'V': ['10001','10001','10001','10001','10001','01010','00100'],
    'R': ['11110','10001','10001','11110','10100','10010','10001'],
}


def yuv(rgb):
    r,g,b=rgb
    # BT.601 studio-range YCbCr; UV order is the remaining hardware uncertainty.
    val=(round(16+0.257*r+0.504*g+0.098*b),
         round(128-0.148*r-0.291*g+0.439*b),
         round(128+0.439*r-0.368*g-0.071*b))
    return tuple(max(16 if i == 0 else 0, min(235 if i == 0 else 255, v)) for i,v in enumerate(val))


def sign26(value):
    return value-(1<<26) if value & (1<<25) else value


class OR1K:
    """The same small instruction encodings as the working Hello Denver payload."""
    def __init__(self, pc):
        self.base=self.pc=pc; self.words=[]; self.labels={}; self.fixups=[]
    def label(self,name):
        if name in self.labels:raise ValueError('Duplicate label: '+name)
        self.labels[name]=self.pc
    def emit(self,w):self.words.append(w & 0xFFFFFFFF);self.pc+=4
    def movhi(self,d,i):self.emit((6<<26)|(d<<21)|(i & 0xFFFF))
    def ori(self,d,a,i):self.emit((0x2A<<26)|(d<<21)|(a<<16)|(i & 0xFFFF))
    def addi(self,d,a,i):
        if not -32768 <= i <= 32767:raise ValueError('Invalid addi immediate')
        self.emit((0x27<<26)|(d<<21)|(a<<16)|(i & 0xFFFF))
    def add(self,d,a,b):self.emit((0x38<<26)|(d<<21)|(a<<16)|(b<<11))
    def lwz(self,d,a,i=0):self.emit((0x21<<26)|(d<<21)|(a<<16)|(i & 0xFFFF))
    def lbz(self,d,a,i=0):self.emit((0x23<<26)|(d<<21)|(a<<16)|(i & 0xFFFF))
    def store(self,op,s,a,i=0):
        i &= 0xFFFF
        self.emit((op<<26)|(((i>>11)&31)<<21)|(a<<16)|(s<<11)|(i & 0x7FF))
    def sw(self,s,a,i=0):self.store(0x35,s,a,i)
    def sb(self,s,a,i=0):self.store(0x36,s,a,i)
    def sfeqi(self,s,i):self.emit((0x2f<<26)|(s<<16)|(i & 0xFFFF))
    def sfnei(self,s,i):self.emit((0x2f<<26)|(1<<21)|(s<<16)|(i & 0xFFFF))
    def _jump(self,op,dest):
        offset=len(self.words);origin=self.pc
        self.emit(op<<26);self.fixups.append((offset,origin,op,dest))
        self.emit(0x15000000)  # explicit nop; works in both delay/no-delay modes
    def j(self,dest):self._jump(0,dest)
    def jal(self,dest):self._jump(1,dest)
    def bf(self,dest):self._jump(4,dest)
    def jr(self,s):self.emit((0x11<<26)|(s<<11));self.emit(0x15000000)
    def assemble(self):
        for idx,site,op,dest in self.fixups:
            target=self.labels[dest] if isinstance(dest,str) else dest
            if (target-site)%4:raise ValueError('Unaligned jump')
            delta=(target-site)//4
            if not -(1<<25)<=delta<(1<<25):raise ValueError('Jump out of range')
            self.words[idx]=(op<<26)|(delta & 0x3FFFFFF)
        return bytearray(struct.pack('<%dI'%len(self.words),*self.words))


def make_payload():
    text_bitmap=bytes(int(GLYPHS[c][y][x]) for y in range(7) for c in TITLE for x in range(5))
    assert len(text_bitmap)==210
    palette=bytes(v for _,rgb in COLORS for v in yuv(rgb))
    a=OR1K(SCRATCH_ADDR)
    saved=[2,9,14,18,20,22,24,26,28,30]
    stack=4*len(saved)
    a.addi(1,1,-stack)
    for i,r in enumerate(saved):a.sw(r,1,i*4)
    a.addi(3,0,1);a.jal(0x0201E3E4)
    a.ori(14,11,0);a.sfeqi(14,0);a.bf('cleanup')
    # Stock graphics context and black/neutral-chroma initialization, unchanged.
    a.movhi(3,0x0209);a.ori(3,3,0xE060);a.sw(14,3,0)
    a.ori(3,14,0);a.addi(4,0,0);a.ori(5,0,0x8080)
    a.jal(0x0201F30C)
    # DENVER title, familiar 3x3 white luma glyph pixels.
    a.addi(3,0,56*STRIDE+75);a.add(20,14,3)
    font_hi=a.pc;a.movhi(18,0);font_lo=a.pc;a.ori(18,18,0)
    a.addi(3,0,235);a.addi(26,0,7)
    a.label('text_row')
    a.ori(24,20,0);a.addi(22,0,len(TITLE)*5)
    a.label('text_col')
    a.lbz(5,18);a.addi(18,18,1)
    a.sfeqi(5,0);a.bf('text_skip')
    for yy in range(3):
        for xx in range(3):a.sb(3,24,yy*STRIDE+xx)
    a.label('text_skip')
    a.addi(24,24,3);a.addi(22,22,-1);a.sfnei(22,0);a.bf('text_col')
    a.addi(20,20,3*STRIDE);a.addi(26,26,-1);a.sfnei(26,0);a.bf('text_row')
    # Two rows of four tiles. X 18,74,130,186; Y 126,198.
    a.addi(3,0,126*STRIDE+18);a.add(18,14,3)
    a.movhi(3,0x0001);a.ori(3,3,(Y_BYTES+(126//2)*STRIDE+18)&0xFFFF)
    a.add(20,14,3)
    palette_hi=a.pc;a.movhi(28,0);palette_lo=a.pc;a.ori(28,28,0)
    a.addi(30,0,2)
    a.label('tile_row')
    a.addi(22,0,4);a.ori(24,18,0);a.ori(26,20,0)
    a.label('tile_col')
    a.ori(3,24,0);a.ori(7,26,0)
    a.lbz(4,28,0);a.lbz(5,28,1);a.lbz(6,28,2);a.addi(28,28,3)
    a.jal('tile_fill')
    a.addi(24,24,56);a.addi(26,26,56);a.addi(22,22,-1);a.sfnei(22,0);a.bf('tile_col')
    a.addi(18,18,72*STRIDE);a.addi(20,20,36*STRIDE)
    a.addi(30,30,-1);a.sfnei(30,0);a.bf('tile_row')
    a.j('cleanup')
    # Draw 44x44 Y plane luma and 22 chroma rows of 44 interleaved bytes.
    # No addresses outside a 256x320 Y plane + 256x160 UV plane are used.
    a.label('tile_fill')
    a.addi(8,0,44)
    a.label('y_row')
    a.ori(11,3,0);a.addi(2,0,44)
    a.label('y_col')
    a.sb(4,11);a.addi(11,11,1);a.addi(2,2,-1);a.sfnei(2,0);a.bf('y_col')
    a.addi(3,3,STRIDE);a.addi(8,8,-1);a.sfnei(8,0);a.bf('y_row')
    a.addi(8,0,22)
    a.label('uv_row')
    a.ori(11,7,0);a.addi(2,0,22)
    a.label('uv_col')
    a.sb(5,11,0);a.sb(6,11,1);a.addi(11,11,2)
    a.addi(2,2,-1);a.sfnei(2,0);a.bf('uv_col')
    a.addi(7,7,STRIDE);a.addi(8,8,-1);a.sfnei(8,0);a.bf('uv_row')
    a.jr(9)
    a.label('cleanup')
    a.jal(0x0201F3B8)
    for i,r in enumerate(saved):a.lwz(r,1,i*4)
    a.addi(1,1,stack);a.jr(9)
    code=a.assemble()
    font_off=(len(code)+3)&~3
    palette_off=(font_off+len(text_bitmap)+3)&~3
    if palette_off+len(palette)>PAYLOAD_SIZE:
        raise RuntimeError(f'Code/palette exceeds verified {PAYLOAD_SIZE}-byte RAM area: '
                           f'code={len(code)}, font_off={font_off}, palette_off={palette_off}, end={palette_off+len(palette)}')
    for at_hi,at_lo,off,reg in ((font_hi,font_lo,font_off,18),(palette_hi,palette_lo,palette_off,28)):
        address=SCRATCH_ADDR+off
        struct.pack_into('<I',code,at_hi-SCRATCH_ADDR,(6<<26)|(reg<<21)|(address>>16))
        struct.pack_into('<I',code,at_lo-SCRATCH_ADDR,(0x2A<<26)|(reg<<21)|(reg<<16)|(address&0xFFFF))
    payload=bytearray(PAYLOAD_SIZE)
    payload[:len(code)]=code
    payload[font_off:font_off+len(text_bitmap)]=text_bitmap
    payload[palette_off:palette_off+len(palette)]=palette
    meta={'entry':hex(SCRATCH_ADDR),'size_bytes':len(payload),
          'code_bytes':len(code),'font_offset':font_off,
          'palette_offset':palette_off,'palette_yuv':list(palette),
          'title':TITLE,'stock_sha256':STOCK_HASH,
          'sha256':hashlib.sha256(payload).hexdigest(),
          'routine_offsets':{k:hex(v-SCRATCH_ADDR) for k,v in a.labels.items()},
          'hardware_verified':False}
    return bytes(payload),meta


def preview_image(path):
    try:
        from PIL import Image,ImageDraw
    except ImportError:
        print('Pillow not installed; run without --preview to skip PNG generation.')
        return
    im=Image.new('RGB',(SCREEN_W,SCREEN_H),'black');d=ImageDraw.Draw(im)
    for y in range(7):
        for cx,c in enumerate(TITLE):
            for x in range(5):
                if GLYPHS[c][y][x]=='1':
                    xx=75+cx*15+x*3;yy=56+y*3
                    d.rectangle((xx,yy,xx+2,yy+2),fill=(255,255,255))
    for i,(_,rgb) in enumerate(COLORS):
        x=18+(i%4)*56;y=126+(i//4)*72
        d.rectangle((x,y,x+43,y+43),fill=rgb)
    im.save(path)
    print('Saved illustrative preview:',path)


def run(payload,meta,args):
    if args.run is not True:
        print('No USB command sent. Use --run to upload this RAM-only graphics test.')
        return
    try:
        import usb.core
    except ImportError as e:
        raise RuntimeError('PyUSB missing: install with python3 -m pip install pyusb in your local venv') from e
    if not STOCK.is_file():
        raise RuntimeError('Stock firmware missing from this folder')
    stock=STOCK.read_bytes()
    if len(stock)!=STOCK_BYTES or hashlib.sha256(stock).hexdigest()!=STOCK_HASH:
        raise RuntimeError('Firmware backup differs from our exact verified Denver; refusing USB writes')
    if stock[SCRATCH_OFFSET:SCRATCH_OFFSET+PAYLOAD_SIZE]!=b'\x00'*PAYLOAD_SIZE:
        raise RuntimeError('Scratch region differs from original zero bytes; refusing USB writes')
    dev=choose_device(args.vid,args.pid)
    cs=[]
    cfg=dev.get_active_configuration()
    for interface in cfg:
        if (interface.bInterfaceClass,interface.bInterfaceSubClass,interface.bInterfaceProtocol)!=(8,6,80):continue
        epsin=[e.bEndpointAddress for e in interface if (e.bEndpointAddress&0x80) and (e.bmAttributes&3)==2]
        epsout=[e.bEndpointAddress for e in interface if not (e.bEndpointAddress&0x80) and (e.bmAttributes&3)==2]
        if len(epsin)==1 and len(epsout)==1:cs.append((interface.bInterfaceNumber,epsin[0],epsout[0]))
    if cs!=[(4,0x81,0x01)]:
        raise RuntimeError(f'USB interface differs from working profile: {cs}; no RAM writes sent')
    cam=TrialCam(dev,4,0x81,0x01,detach=args.detach)
    written=False
    try:
        verify_runtime(cam,stock)
        print('PASS: Live USB firmware and empty RAM scratch verified.')
        for off in range(0,len(payload),MAX_CHUNK):
            cam.write_ram(SCRATCH_ADDR+off,payload[off:off+MAX_CHUNK])
            written=True
        if read_mem(cam,SCRATCH_ADDR,len(payload))!=payload:
            raise RuntimeError('RAM readback mismatch; aborting before code invocation')
        print('PASS: New graphics code transferred to RAM and read back exactly.')
        for off in range(0,16384,MAX_CHUNK):
            cam.read(memory_read_cdb(0x02001000+off),MAX_CHUNK)
        print('Executing graphics test from RAM; no SPI update commands sent...')
        answer=cam.invoke()
        print('USB callback returned:',answer.hex())
        print('Check the Denver display for DENVER and eight color tiles.')
        print('If red appears blue or vice versa, tell me: chroma ordering is being tested.')
        log={'time_utc':datetime.now(timezone.utc).isoformat(),
             'version':'graphics-01','usb_reply':answer.hex(),
             'payload_sha256':meta['sha256'],'usb_ram_only':True,
             'hardware_screen_observed_by_user':None}
        (HERE/'denver_graphics_result.json').write_text(json.dumps(log,indent=2)+'\n')
    finally:
        if written:
            try:
                for off in range(0,PAYLOAD_SIZE,MAX_CHUNK):
                    cam.write_ram(SCRATCH_ADDR+off,b'\x00'*min(MAX_CHUNK,PAYLOAD_SIZE-off))
                if read_mem(cam,SCRATCH_ADDR,PAYLOAD_SIZE)!=b'\x00'*PAYLOAD_SIZE:
                    print('WARNING: RAM restore readback mismatch; power-cycle the camera.',file=sys.stderr)
                else:print('RAM scratch restored to zeros.')
            except Exception as e:
                print('WARNING: Could not restore RAM; power-cycle camera:',str(e),file=sys.stderr)
        cam.close()


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--run',action='store_true',help='Actually execute RAM-only graphics test over USB')
    parser.add_argument('--preview',action='store_true',help='Generate an illustrative preview PNG (requires Pillow)')
    parser.add_argument('--detach',action='store_true',help='Safely capture Buildwin USB disk on macOS; requires sudo')
    parser.add_argument('--vid',type=lambda v:int(v,0),help='Optional known USB vendor ID')
    parser.add_argument('--pid',type=lambda v:int(v,0),help='Optional known USB product ID')
    args=parser.parse_args()
    try:
        payload,meta=make_payload()
        print('Denver graphics RAM payload:',len(payload),'bytes; SHA256',meta['sha256'])
        if args.preview:preview_image(HERE/'denver_graphics_preview.png')
        if args.run and not args.detach:
            raise RuntimeError('Use --run --detach under sudo to capture the Mac storage interface safely')
        run(payload,meta,args)
    except Exception as e:
        print('TEST STOPPED:',str(e),file=sys.stderr)
        return 1
    return 0

if __name__=='__main__':sys.exit(main())

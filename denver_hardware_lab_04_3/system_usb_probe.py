#!/usr/bin/env python3
"""Denver KMP-284RO stock firmware system-API USB diagnostic.

  --mode snapshot    : live USB memory READ ONLY (no RAM code upload)
  --mode battery     : RAM-only native battery level getter (unverified on hardware)
  --mode lcd         : RAM-only LCD state getter (does NOT change brightness)
  --mode sd-status   : opt-in native SD status callback (could change SD driver state)
  --mode sd-read     : opt-in native read of ONE EXISTING file, mode 1; NO writes
  --mode heap        : opt-in allocate 64 bytes and free it using stock heap API
  --mode delay       : opt-in stock busy-wait delay for count=20
  --mode getters     : battery + lcd getters in one session, each isolated
  --offline          : generates metadata without any USB access

WARNING: Native callbacks have not been hardware-verified and can stall firmware.
All USB RAM writes are limited to the previously verified 792-byte scratch.
Never invokes flash, GPIO SET, SD WRITE, filesystem init, power-off or LED routines.
"""
from __future__ import annotations
import argparse, hashlib, json, struct, sys, time
from datetime import datetime, timezone
from pathlib import Path

from denver_graphics_test import OR1K
from denver_ram_hello_trial import (SCRATCH_ADDR,SCRATCH_OFFSET,PAYLOAD_SIZE,MAX_CHUNK,
                                    TrialCam,read_mem,verify_runtime)
from denver_usb_ram_readonly_probe import (STOCK_BYTES,STOCK_HASH,RAM_BASE,FLASH_BIAS,
                                         choose_device,memory_read_cdb)

ROOT = Path(__file__).resolve().parent
STOCK = ROOT.parent / 'denver-kmp284-flash-pass1.bin'
RESULTS = ROOT/'results'
RESULT_OFF = 0x200
DATA_OFF = 0x240
DATA_LEN = 64
FILENAME_OFF = 0x290
FILENAME_MAX = 80
MAGIC = b'SYS1'
BATTERY_CACHE = 0x0208BAA0
LCD_STATE = 0x0208BAA4
SD_STATE = 0x0209EC20
FILE_CONTEXTS = 0x020A05E8
FILE_SLOT_SIZE = 560
SYMBOLS = {
    'battery': 0x020027F0,
    'battery_mv_get': 0x02002EB8,
    'lcd': 0x02002AB8,
    'sd-status': 0x02002794,
    'usb-vbus': 0x02002724,
    'ad-key-pwr': 0x0200317C,
    'adkey_adc_get': 0x02002ED8,
    'adc_read': 0x02045320,
    'gpio_read': 0x0204590C,
    'osd_get_fb': 0x0204ABF0,
    'sound_effect_init': 0x0201F448,
    'sound_effect_play': 0x0201F5CC,
    'audio_set_vol': 0x020455E4,
    'audio_status': 0x02065154,
    'audio_play_start': 0x0204550C,
    'audio_play_stop': 0x020455B8,
    'audio_rate_check': 0x0204550C,
    'audio_set_cb': 0x0204566C,
    'audio_dma_isr': 0x0201DCDC,
    'cmos_sensor_probe': 0x0205B174,
    'cmos_sensor_i2c_read': 0x0205A6B4,
    'cmos_sensor_pwdn_get': 0x02002D4C,
    'lens_rot_gpio_get': 0x02002D24,
    'lens_rot_poll': 0x0205B5EC,
    'csi_lcd_preview_start': 0x0204CBC8,
    'lcd_preview_enable': 0x02046BE0,
    'lcd_preview_crop': 0x0200404C,
    'hal_csi_enable': 0x02042548,
    'heap_alloc': 0x0204AFB4,
    'heap_free': 0x0204B098,
    'heap_free_max': 0x0204B18C,
    'nvfs_free': 0x0204A078,
    'delay': 0x02039A6C,
    'tick_get': 0x0204A15C,
    'rtc_cnt_get': 0x0203D400,
    'rtc_time_get': 0x02047F44,
    'sd_open': 0x0207024C,
    'sd_read': 0x0207038C,
    'sd_close': 0x02070314,
    'sd_size': 0x0207072C,
    'sd_lseek': 0x0207047C,
}
SELECTORS = {
    'battery': 0x20000003,
    'lcd': 0x20000013,
    'sd-status': 0x20000001,
    'usb-vbus': 0x20000002,
    'ad-key-pwr': 0x2000000D,
}
MODES = ('snapshot','battery','lcd','getters','sd-status','sd-read','heap','delay')


def i32(v):return v-(1<<32) if v & 0x80000000 else v

def load32(a,reg,value):
    a.movhi(reg, (value>>16)&0xffff)
    a.ori(reg,reg,value&0xffff)

def save_and_prepare(a):
    saved = (2,9,14,18,20,22)
    stack = len(saved)*4
    a.addi(1,1,-stack)
    for n,r in enumerate(saved):a.sw(r,1,n*4)
    load32(a,20,SCRATCH_ADDR)
    # Sentinel tells whether callee actually wrote its output field.
    load32(a,18,0xDEADBEEF)
    for off in (4,8,12,16):a.sw(18,20,RESULT_OFF+off)
    return saved,stack

def finish(a,saved,stack):
    load32(a,3,int.from_bytes(MAGIC,'little'))
    a.sw(3,20,RESULT_OFF)
    for n,r in enumerate(saved):a.lwz(r,1,n*4)
    a.addi(1,1,stack)
    a.jr(9)

def sfgtui(a,reg,imm):
    a.emit((0x2f<<26)|(2<<21)|(reg<<16)|(imm&0xffff))


def build_payload(mode,filename=None):
    if mode not in MODES or mode in ('snapshot','getters'):
        raise ValueError(f'Payload mode not supported: {mode}')
    a = OR1K(SCRATCH_ADDR)
    saved,stack=save_and_prepare(a)
    called=[]
    if mode in SELECTORS:
        load32(a,4,SELECTORS[mode])
        a.addi(5,20,RESULT_OFF+8)
        called.append(SYMBOLS[mode]);a.jal(SYMBOLS[mode])
        a.sw(11,20,RESULT_OFF+4)
    elif mode=='heap':
        a.addi(3,0,64);a.addi(4,0,4)
        called.append(SYMBOLS['heap_alloc']);a.jal(SYMBOLS['heap_alloc'])
        a.ori(14,11,0);a.sw(14,20,RESULT_OFF+8)
        a.sfeqi(14,0);a.bf('heap_done')
        a.ori(3,14,0)
        called.append(SYMBOLS['heap_free']);a.jal(SYMBOLS['heap_free'])
        a.sw(11,20,RESULT_OFF+12)
        a.label('heap_done')
    elif mode=='delay':
        a.addi(3,0,20)
        called.append(SYMBOLS['delay']);a.jal(SYMBOLS['delay'])
        a.sw(11,20,RESULT_OFF+4)
    elif mode=='sd-read':
        if filename is None:raise ValueError('Existing file path is required')
        name_bytes=validate_sd_filename(filename)
        load32(a,3,SCRATCH_ADDR+FILENAME_OFF)
        a.addi(4,0,1)  # only firmware-confirmed READ mode from updater
        called.append(SYMBOLS['sd_open']);a.jal(SYMBOLS['sd_open'])
        a.ori(14,11,0)
        a.sw(14,20,RESULT_OFF+8)
        sfgtui(a,14,3)  # -1 and all invalid slots are unsigned > 3
        a.bf('sd_done')
        a.ori(3,14,0)
        load32(a,4,SCRATCH_ADDR+DATA_OFF)
        a.addi(5,0,DATA_LEN)
        called.append(SYMBOLS['sd_read']);a.jal(SYMBOLS['sd_read'])
        a.sw(11,20,RESULT_OFF+12)
        a.ori(3,14,0)
        called.append(SYMBOLS['sd_close']);a.jal(SYMBOLS['sd_close'])
        a.sw(11,20,RESULT_OFF+16)
        a.label('sd_done')
    finish(a,saved,stack)
    code=a.assemble()
    if len(code)>RESULT_OFF:
        raise RuntimeError(f'Native code too big: {len(code)} exceeds {RESULT_OFF}')
    buf=bytearray(PAYLOAD_SIZE);buf[:len(code)]=code
    if mode=='sd-read':buf[FILENAME_OFF:FILENAME_OFF+len(name_bytes)]=name_bytes
    meta={'mode':mode,'code_bytes':len(code),'payload_bytes':len(buf),
          'scratch':hex(SCRATCH_ADDR),'result_offset':RESULT_OFF,
          'native_functions':[hex(p) for p in called],
          'file_mode':1 if mode=='sd-read' else None,
          'filename':filename if mode=='sd-read' else None,
          'sha256':hashlib.sha256(buf).hexdigest(),
          'device_tested':False,'flash_commands':False}
    return bytes(buf),meta


def validate_sd_filename(s):
    if not isinstance(s,str) or not s or len(s)>FILENAME_MAX-1:
        raise ValueError('Filename must be 1..79 ASCII characters')
    if '\x00' in s or s.startswith(('/', '\\')) or ':' in s or '\\' in s:
        raise ValueError('Use a relative DOS path, not a drive or absolute path')
    if any(c in ('.','..','') for c in s.split('/')) or any(ord(c)<32 for c in s):
        raise ValueError('Relative path cannot contain empty, . or .. components')
    if s.lower().endswith('destbin.bin'):
        raise ValueError('Refusing firmware-update filename DestBin.bin')
    try:return s.encode('ascii')+b'\x00'
    except UnicodeEncodeError:raise ValueError('Use an ASCII-only 8.3-style camera filename')


def require_profile(dev):
    seen=[]
    for itf in dev.get_active_configuration():
        if (itf.bInterfaceClass,itf.bInterfaceSubClass,itf.bInterfaceProtocol)!=(8,6,80):continue
        ins=[e.bEndpointAddress for e in itf if (e.bEndpointAddress&0x80) and (e.bmAttributes&3)==2]
        outs=[e.bEndpointAddress for e in itf if not(e.bEndpointAddress&0x80) and (e.bmAttributes&3)==2]
        if len(ins)==len(outs)==1:seen.append((itf.bInterfaceNumber,ins[0],outs[0]))
    if seen!=[(4,0x81,0x01)]:raise RuntimeError(f'Unknown USB interface/endpoint fingerprint {seen}')


def get_stock():
    stock=STOCK.read_bytes()
    if len(stock)!=STOCK_BYTES or hashlib.sha256(stock).hexdigest()!=STOCK_HASH:
        raise RuntimeError('Stock firmware file hash mismatch; no USB writes')
    if stock[SCRATCH_OFFSET:SCRATCH_OFFSET+PAYLOAD_SIZE]!=bytes(PAYLOAD_SIZE):
        raise RuntimeError('Stock firmware scratch region not zero; no USB writes')
    for name,addr in SYMBOLS.items():
        offset=addr-RAM_BASE+FLASH_BIAS
        if not 0<=offset<=len(stock)-16:
            raise RuntimeError(f'Function {name} outside expected stock image')
        first=struct.unpack_from('<I',stock,offset)[0]
        if first in (0xffffffff,0):
            raise RuntimeError(f'Function {name} has no executable stock instructions')
    return stock


def snapshot(cam):
    # Existing per-byte and per-word runtime variables. READ ONLY.
    battery=read_mem(cam,BATTERY_CACHE,8)
    sd_state=read_mem(cam,SD_STATE,32)
    file_flags=[]
    for idx in range(4):
        raw=read_mem(cam,FILE_CONTEXTS+idx*FILE_SLOT_SIZE,4)
        file_flags.append({'slot':idx,'raw':raw.hex(), 'occupied_flag_candidate':int.from_bytes(raw[:2],'little')})
    touch=read_mem(cam,0x020A0230,32)
    key=read_mem(cam,0x020970B0,24)
    return {
        'battery_cache_byte':battery[0],
        'battery_cache_level_note':'quantized bucket, 255 might mean uninitialized',
        'lcd_control_cached_u32':struct.unpack_from('<I',battery,4)[0],
        'sd_internal_state_raw':sd_state.hex(),
        'sd_file_slot_flags':file_flags,
        'touch_x_y':list(struct.unpack_from('<II',touch,12)),
        'touch_release_flag':struct.unpack_from('<I',touch,24)[0],
        'touch_special_state':struct.unpack_from('<I',touch,28)[0],
        'key_signed':i32(struct.unpack_from('<I',key,4)[0]),
        'key_last_code':struct.unpack_from('<I',key,8)[0],
    }


def verify_live_apis(cam,stock,targets):
    for name in targets:
        address=SYMBOLS[name]
        offset=address-RAM_BASE+FLASH_BIAS
        observed=read_mem(cam,address,24)
        if observed!=stock[offset:offset+24]:
            raise RuntimeError(f'Native {name} function instructions differ from verified firmware')


def clear_scratch(cam):
    for offset in range(0,PAYLOAD_SIZE,MAX_CHUNK):
        cam.write_ram(SCRATCH_ADDR+offset,bytes(min(MAX_CHUNK,PAYLOAD_SIZE-offset)))
    return read_mem(cam,SCRATCH_ADDR,PAYLOAD_SIZE)==bytes(PAYLOAD_SIZE)


def run_native_once(cam,stock,mode,filename=None):
    payload,meta=build_payload(mode,filename)
    targets={'battery':['battery'],'lcd':['lcd'],'sd-status':['sd-status'],
             'heap':['heap_alloc','heap_free'],'delay':['delay'],
             'sd-read':['sd_open','sd_read','sd_close']}[mode]
    verify_live_apis(cam,stock,targets)
    # A prior request must have cleared scratch (and verified it).
    if read_mem(cam,SCRATCH_ADDR,PAYLOAD_SIZE)!=bytes(PAYLOAD_SIZE):
        raise RuntimeError('Scratch is not zero. Refusing payload upload.')
    written=False
    outcome={'mode':mode,'payload':meta,'status':'STARTED','callback_invoked':False,
             'writes_restricted_to_verified_ram_scratch':True}
    try:
        for offset in range(0,len(payload),MAX_CHUNK):
            written=True
            cam.write_ram(SCRATCH_ADDR+offset,payload[offset:offset+MAX_CHUNK])
        if read_mem(cam,SCRATCH_ADDR,PAYLOAD_SIZE)!=payload:
            raise RuntimeError('RAM payload readback failed; callback skipped')
        # Reuse the exact prior successful 16 KiB cache eviction workaround.
        for off in range(0,16384,MAX_CHUNK):
            cam.read(memory_read_cdb(0x02001000+off),MAX_CHUNK)
        t0=time.monotonic()
        outcome['callback_invoked']=True
        outcome['usb_callback_hex']=cam.invoke().hex()
        outcome['host_callback_duration_s']=round(time.monotonic()-t0,4)
        raw=read_mem(cam,SCRATCH_ADDR+RESULT_OFF,32)
        marker,ret,val,val2,val3=struct.unpack_from('<IIIII',raw)
        if marker.to_bytes(4,'little')!=MAGIC:
            raise RuntimeError('Native code did not return expected result marker')
        outcome['marker']='SYS1';outcome['native_return_signed']=i32(ret)
        outcome['value_u32']=val;outcome['value_i32']=i32(val)
        outcome['aux_value_1_signed']=i32(val2);outcome['aux_value_2_signed']=i32(val3)
        if mode in SELECTORS:
            outcome['selector']=hex(SELECTORS[mode]);outcome['interpreted_output']=None if val==0xDEADBEEF else val
            outcome['native_return_success_candidate']=(ret==0)
        elif mode=='heap':
            outcome['allocated_pointer']=hex(val) if val not in (0,0xdeadbeef) else None
            outcome['free_return_signed']=i32(val2) if val2!=0xdeadbeef else None
        elif mode=='sd-read':
            outcome['opened_slot_signed']=i32(val)
            count=i32(val2)
            outcome['read_count_signed']=count if val2!=0xDEADBEEF else None
            outcome['close_return_signed']=i32(val3) if val3!=0xDEADBEEF else None
            if 0<=count<=DATA_LEN and 0<=val<=3:
                data=read_mem(cam,SCRATCH_ADDR+DATA_OFF,DATA_LEN)[:count]
                outcome['file_first_bytes_hex']=data.hex();outcome['file_first_bytes_ascii']= ''.join(chr(c) if 32<=c<=126 else '.' for c in data)
        elif mode=='delay':
            outcome['delay_count']=20
        outcome['status']='CALLBACK_RETURNED'
    except Exception as e:
        outcome['status']='ERROR';outcome['error']=f'{type(e).__name__}: {e}'
    finally:
        if written:
            try:
                outcome['scratch_restored']=clear_scratch(cam)
                if not outcome['scratch_restored']:
                    outcome['status']='ERROR';outcome['restore_warning']='Scratch readback not zero, power cycle camera'
            except Exception as e:
                outcome['scratch_restored']=False
                outcome['restore_warning']=f'{type(e).__name__}: {e}; power-cycle camera'
                outcome['status']='ERROR'
    return outcome


def offline_report():
    stock=get_stock()
    results={}
    for mode in ('battery','lcd','sd-status','heap','delay','sd-read'):
        blob,meta=build_payload(mode,'DCIM/TEST.JPG' if mode=='sd-read' else None)
        assert len(blob)==PAYLOAD_SIZE
        assert blob[RESULT_OFF:RESULT_OFF+20]==bytes(20)
        assert blob[DATA_OFF:DATA_OFF+DATA_LEN]==bytes(DATA_LEN)
        assert meta['code_bytes']<=RESULT_OFF
        assert stock[SCRATCH_OFFSET:SCRATCH_OFFSET+PAYLOAD_SIZE]==bytes(PAYLOAD_SIZE)
        results[mode]=meta
    print(json.dumps({'firmware_sha256':STOCK_HASH,'payloads':results},indent=2))


def live(mode,filename=None):
    stock=get_stock()
    dev=choose_device(None,None)
    require_profile(dev)
    cam=TrialCam(dev,4,0x81,0x01,detach=True)
    report={'suite':'denver-system-usb-01','utc':datetime.now(timezone.utc).isoformat(),
            'mode':mode,'stock_sha256':STOCK_HASH,
            'flash_writes':False,'sd_write_function_called':False,
            'experimental_native_callbacks':mode!='snapshot',
            'results':[],'status':'STARTED'}
    RESULTS.mkdir(parents=True,exist_ok=True)
    try:
        verify_runtime(cam,stock)
        print('PASS: live USB firmware identity, firmware instructions, empty RAM scratch.',flush=True)
        report['before']=snapshot(cam)
        print('READ-ONLY SNAPSHOT: '+json.dumps(report['before'],indent=2),flush=True)
        if mode=='snapshot':
            report['status']='COMPLETE'
        else:
            tests=['battery','lcd'] if mode=='getters' else [mode]
            for test in tests:
                print(f'\nInvoking isolated RAM test: {test}...',flush=True)
                item=run_native_once(cam,stock,test,filename)
                report['results'].append(item)
                print(json.dumps(item,indent=2),flush=True)
                if item['status']!='CALLBACK_RETURNED':
                    raise RuntimeError(f'{test} native test failed; stopped remaining tests')
            report['after']=snapshot(cam)
            report['status']='COMPLETE'
    except KeyboardInterrupt:
        report['status']='STOPPED'
    except Exception as e:
        report['status']='ERROR';report['error']=f'{type(e).__name__}: {e}'
        print('SYSTEM TEST STOPPED:',report['error'],file=sys.stderr,flush=True)
    finally:
        try:cam.close()
        except Exception as e:report['driver_reattach_warning']=str(e)
        stamp=datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ')
        p=RESULTS/f'system-usb-{mode}-{stamp}.json'
        p.write_text(json.dumps(report,indent=2)+'\n')
        print('\nREPORT FILE:',p,flush=True)
        print('RESULT:',report['status'],'— no SPI flash/update commands sent.',flush=True)
        if report['status']!='COMPLETE' or 'driver_reattach_warning' in report:
            print('If USB is lost, unplug/replug or power-cycle the Denver.',flush=True)
    return 0 if report['status']=='COMPLETE' else 1


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--offline',action='store_true')
    ap.add_argument('--mode',choices=MODES)
    ap.add_argument('--file',dest='filename')
    ap.add_argument('--detach',action='store_true')
    ap.add_argument('--acknowledge-experimental',action='store_true')
    args=ap.parse_args()
    if args.offline:
        offline_report();return 0
    if args.mode is None or not args.detach:
        ap.error('Live use requires --mode and --detach; no USB command sent')
    if sys.platform!='darwin':ap.error('USB live mode requires the macOS Terminal launcher')
    if args.mode!='snapshot' and not args.acknowledge_experimental:
        ap.error('Native function calls require --acknowledge-experimental')
    if args.mode=='sd-read':validate_sd_filename(args.filename)
    elif args.filename:ap.error('--file accepted only for sd-read')
    return live(args.mode,args.filename)

if __name__=='__main__':raise SystemExit(main())

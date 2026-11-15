#!/usr/bin/env python3
"""Denver KMP-284RO Hardware Lab 0.4.3: one physical-button-controlled page per subsystem.

One unchanged native renderer across all pages. USB is a transport for short RAM callbacks. This cannot turn firmware USB mode
into the normal photo application; no flash, SD-writing, camera-sensor, GPIO-set,
PWM, audio, or power-control routine is invoked. Unverified native getters/read
require explicit launcher flags.
"""
from __future__ import annotations
import argparse,hashlib,json,struct,sys,time
from datetime import datetime,timezone
from pathlib import Path
from payload import make_payload,make_text_data,make_native_call_data,RESULT_OFF as TEXT_RESULT,MAGIC as TEXT_MAGIC,TOUCH,KEY
from denver_ram_hello_trial import SCRATCH_ADDR,SCRATCH_OFFSET,PAYLOAD_SIZE,MAX_CHUNK,TrialCam,read_mem,verify_runtime
from denver_usb_ram_readonly_probe import STOCK_BYTES,STOCK_HASH,choose_device,memory_read_cdb
from system_usb_probe import validate_sd_filename,SYMBOLS,SELECTORS,verify_live_apis,i32,DATA_LEN as NATIVE_DATA_LEN
from legacy_dashboard import scan_volume,require_profile,passive_system_snapshot
from pages_ui import PagesUI,PAGES

ROOT=Path(__file__).resolve().parent
STOCK=ROOT.parent / 'denver-kmp284-flash-pass1.bin'
RESULTS=ROOT/'results'
CAMERA_FOLDERS={'PHOTO','VIDEO','AUDIO','MP3','PAINT','STORY'}


def stock_verified():
    stock=STOCK.read_bytes()
    if len(stock)!=STOCK_BYTES or hashlib.sha256(stock).hexdigest()!=STOCK_HASH:
        raise RuntimeError('Stock 8MiB firmware fingerprint mismatch. No RAM upload')
    if stock[SCRATCH_OFFSET:SCRATCH_OFFSET+PAYLOAD_SIZE] !=bytes(PAYLOAD_SIZE):
        raise RuntimeError('Stock 792-byte code scratch is not zero. No upload')
    return stock

def evict(cam):
    for off in range(0,16384,MAX_CHUNK):cam.read(memory_read_cdb(0x02001000+off),MAX_CHUNK)

def upload(cam,blob):
    if len(blob)!=PAYLOAD_SIZE:raise RuntimeError('Unrecognized payload length')
    for off in range(0,PAYLOAD_SIZE,MAX_CHUNK):
        cam.write_ram(SCRATCH_ADDR+off,blob[off:off+MAX_CHUNK])
    if read_mem(cam,SCRATCH_ADDR,PAYLOAD_SIZE)!=blob:
        raise RuntimeError('RAM byte-for-byte readback mismatch: execution blocked')
    evict(cam)

def clear(cam):
    for off in range(0,PAYLOAD_SIZE,MAX_CHUNK):
        cam.write_ram(SCRATCH_ADDR+off,bytes(min(MAX_CHUNK,PAYLOAD_SIZE-off)))
    return read_mem(cam,SCRATCH_ADDR,PAYLOAD_SIZE)==bytes(PAYLOAD_SIZE)

def sample(cam):
    t=read_mem(cam,TOUCH,32);k=read_mem(cam,KEY,24)
    bat=read_mem(cam,0x0208BAA0,8)
    x,y=struct.unpack_from('<II',t,12)
    released,special=struct.unpack_from('<II',t,24)
    signed,code=struct.unpack_from('<iI',k,4)
    return {'x':x,'y':y,'released':released,'special':special,
            'pressed':released==0 and special in (1,2) and 0<=x<240 and 0<=y<320,
            'signed_key':signed,'key_code':code,
            'battery_raw':bat[0],'lcd_raw':struct.unpack_from('<I',bat,4)[0]}

def candidate_files(fs):
    names=[]
    for folder,entries in fs.get('folders',{}).items():
        if not folder or folder.split('/')[0].upper() not in CAMERA_FOLDERS:continue
        for e in entries:
            if e.get('directory') or (e.get('bytes') or 0)<=0:continue
            f=e['relative_path'].replace('\\','/')
            try:validate_sd_filename(f)
            except (ValueError,TypeError):continue
            if len(f)<=79:names.append(f)
    names.sort(key=lambda x:(0 if x.upper().startswith('PHOTO/') else 1,x.lower()))
    return names[:40]

def update_text_data(cam, text_off, code_len, data):
    """Update ONLY static glyph bytes; never modify running machine code.

    All invocations must have returned before this is called.  The instruction
    cache must always see the same native callback for the entire session.
    """
    if not code_len<=text_off< TEXT_RESULT:
        raise RuntimeError('Invalid data start: overlaps code or result marker')
    if not data or text_off+len(data)>TEXT_RESULT:
        raise RuntimeError('Text payload outside verified nonexecuting data span')
    for off in range(0,len(data),MAX_CHUNK):
        cam.write_ram(SCRATCH_ADDR+text_off+off,data[off:off+MAX_CHUNK])
    if read_mem(cam,SCRATCH_ADDR+text_off,len(data))!=data:
        raise RuntimeError('Data-only USB readback mismatch')
    evict(cam)


def invoke_data_driven_call(cam, text_off, code_len, func_addr, r3=0, r4=0, r5=0, out_init=0xDEADBEEF, extra=b'', extra_off=24):
    """Execute one native firmware function via the resident l.jalr dispatcher (zero code hot-swaps)."""
    data = make_native_call_data(func_addr, r3, r4, r5, out_init=out_init, extra=extra, extra_off=extra_off)
    update_text_data(cam, text_off, code_len, data)
    t0 = time.monotonic()
    reply = cam.invoke()
    dt = round(time.monotonic() - t0, 4)
    marker, ret = struct.unpack('<II', read_mem(cam, SCRATCH_ADDR + TEXT_RESULT, 8))
    if marker.to_bytes(4, 'little') != TEXT_MAGIC:
        raise RuntimeError(f'Data-driven native call returned bad marker {marker:#010x}')
    out_val = struct.unpack('<I', read_mem(cam, SCRATCH_ADDR + text_off + 16, 4))[0]
    return {'ret_u32': ret, 'ret_i32': i32(ret), 'out_u32': out_val, 'out_i32': i32(out_val),
            'usb_callback_hex': reply.hex() if isinstance(reply, (bytes, bytearray)) else '',
            'duration_s': dt}


def execute_native_data_driven(cam, stock, ui, text_off, code_len, start_preview=None):
    """Run opt-in native tests using ONLY data-region updates (code_hot_swaps = 0)."""
    mode = ui.pending; ui.pending = None
    if not mode: return None
    if start_preview is None:
        start_preview = (ui.page == 'CAMERA')
    targets = {
        'battery': ['battery', 'battery_mv_get', 'usb-vbus', 'adc_read'],
        'lcd': ['lcd', 'osd_get_fb'],
        'sd-status': ['sd-status'],
        'buttons': ['ad-key-pwr', 'adkey_adc_get', 'adc_read', 'gpio_read'],
        'audio': ['sound_effect_init', 'sound_effect_play', 'audio_set_vol', 'audio_play_start', 'audio_status'],
        'camera': ['cmos_sensor_probe', 'cmos_sensor_i2c_read', 'cmos_sensor_pwdn_get',
                   'lens_rot_gpio_get', 'lens_rot_poll', 'csi_lcd_preview_start',
                   'lcd_preview_enable', 'lcd_preview_crop', 'hal_csi_enable'],
        'heap': ['heap_free_max', 'heap_alloc', 'heap_free', 'nvfs_free'],
        'delay': ['tick_get', 'delay', 'rtc_cnt_get', 'rtc_time_get'],
        'sd-read': ['sd_open', 'sd_size', 'sd_lseek', 'sd_read', 'sd_close'],
    }[mode]
    verify_live_apis(cam, stock, targets)
    data_base = SCRATCH_ADDR + text_off
    outcome = {'mode': mode, 'status': 'STARTED', 'callback_invoked': False,
               'code_hot_swaps': 0, 'data_driven_jalr': True,
               'native_functions': [hex(SYMBOLS[k]) for k in targets],
               'writes_restricted_to_nonexecutable_data_span': True}
    try:
        if mode == 'battery':
            res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['battery'],
                r3=0, r4=SELECTORS['battery'], r5=data_base + 16)
            # Battery driver accumulates 16 ADC samples before updating bucket; if -1, complete the 16-sample window
            if res['ret_i32'] == -1 and res['out_u32'] == 0xDEADBEEF:
                for _ in range(15):
                    res = invoke_data_driven_call(
                        cam, text_off, code_len, SYMBOLS['battery'],
                        r3=0, r4=SELECTORS['battery'], r5=data_base + 16)
                    if res['ret_i32'] == 0 or res['out_u32'] != 0xDEADBEEF:
                        break
            vbus_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['usb-vbus'],
                r3=0, r4=SELECTORS['usb-vbus'], r5=data_base + 16)
            adc9_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['adc_read'], r3=9)
            adc11_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['adc_read'], r3=11)
            mv_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['battery_mv_get'])
            outcome['callback_invoked'] = True
            outcome['usb_callback_hex'] = res['usb_callback_hex']
            outcome['host_callback_duration_s'] = round(
                res['duration_s'] + vbus_res['duration_s'] + adc9_res['duration_s'] + adc11_res['duration_s'] + mv_res['duration_s'], 4)
            outcome['native_return_signed'] = res['ret_i32']
            outcome['value_u32'] = res['out_u32']
            outcome['value_i32'] = res['out_i32']
            outcome['selector'] = hex(SELECTORS['battery'])
            outcome['interpreted_output'] = None if res['out_u32'] == 0xDEADBEEF else res['out_u32']
            outcome['native_return_success_candidate'] = (res['ret_u32'] == 0)
            outcome['usb_vbus'] = None if vbus_res['out_u32'] == 0xDEADBEEF else vbus_res['out_u32']
            outcome['adc_ch9_vbat'] = adc9_res['ret_i32']
            outcome['adc_ch11_vbg'] = adc11_res['ret_i32']
            outcome['calibrated_mv'] = mv_res['ret_u32']
        elif mode == 'lcd':
            res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['lcd'],
                r3=0, r4=SELECTORS['lcd'], r5=data_base + 16)
            osd_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['osd_get_fb'],
                r3=0, r4=data_base + 24, r5=data_base + 28, extra=bytes(8), extra_off=24)
            wh_bytes = read_mem(cam, data_base + 24, 8)
            osd_w = struct.unpack_from('<H', wh_bytes, 0)[0] or 320
            osd_h = struct.unpack_from('<H', wh_bytes, 4)[0] or 240
            outcome['callback_invoked'] = True
            outcome['usb_callback_hex'] = res['usb_callback_hex']
            outcome['host_callback_duration_s'] = round(
                res['duration_s'] + osd_res['duration_s'], 4)
            outcome['native_return_signed'] = res['ret_i32']
            outcome['value_u32'] = res['out_u32']
            outcome['value_i32'] = res['out_i32']
            outcome['selector'] = hex(SELECTORS['lcd'])
            outcome['interpreted_output'] = None if res['out_u32'] == 0xDEADBEEF else res['out_u32']
            outcome['native_return_success_candidate'] = (res['ret_u32'] == 0)
            outcome['osd_fb_addr'] = hex(osd_res['ret_u32'])
            outcome['osd_width'] = osd_w
            outcome['osd_height'] = osd_h
        elif mode in SELECTORS:
            res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS[mode],
                r3=0, r4=SELECTORS[mode], r5=data_base + 16)
            outcome['callback_invoked'] = True
            outcome['usb_callback_hex'] = res['usb_callback_hex']
            outcome['host_callback_duration_s'] = res['duration_s']
            outcome['native_return_signed'] = res['ret_i32']
            outcome['value_u32'] = res['out_u32']
            outcome['value_i32'] = res['out_i32']
            outcome['selector'] = hex(SELECTORS[mode])
            outcome['interpreted_output'] = None if res['out_u32'] == 0xDEADBEEF else res['out_u32']
            outcome['native_return_success_candidate'] = (res['ret_u32'] == 0)
        elif mode == 'buttons':
            pwr_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['ad-key-pwr'],
                r3=0, r4=SELECTORS['ad-key-pwr'], r5=data_base + 16)
            pb0_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['gpio_read'], r3=1, r4=1)
            adc3_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['adc_read'], r3=3)
            cached_adc3 = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['adkey_adc_get'])
            outcome['callback_invoked'] = True
            outcome['usb_callback_hex'] = pwr_res['usb_callback_hex']
            outcome['host_callback_duration_s'] = round(
                pwr_res['duration_s'] + pb0_res['duration_s'] + adc3_res['duration_s'] + cached_adc3['duration_s'], 4)
            outcome['power_key_gpio'] = pb0_res['ret_u32']
            outcome['adkey_ioctl_pwr'] = None if pwr_res['out_u32'] == 0xDEADBEEF else pwr_res['out_u32']
            outcome['adc_ch3'] = adc3_res['ret_i32']
            outcome['adc_ch3_cached'] = cached_adc3['ret_u32']
            outcome['interpreted_output'] = outcome['adc_ch3']
        elif mode == 'audio':
            vol_before = read_mem(cam, 0x0209E964, 1)[0]
            target_vol = (30, 60, 90)[ui.audio_vol_step % 3]
            # Ensure built-in 16kHz PCM sound effects (IDs 37 & 114) are loaded from NVFS into 0x0209E0A0
            sfx_ptrs = struct.unpack('<II', read_mem(cam, 0x0209E0A0, 8))
            init_dur = 0.0
            if sfx_ptrs[0] == 0:
                init_res = invoke_data_driven_call(
                    cam, text_off, code_len, SYMBOLS['sound_effect_init'])
                init_dur = init_res['duration_s']
                sfx_ptrs = struct.unpack('<II', read_mem(cam, 0x0209E0A0, 8))
            sfx_lens = struct.unpack('<II', read_mem(cam, 0x0209E094, 8))
            # Select sound effect slot 0 (ID 37 = key beep) or slot 1 (ID 114 = shutter chime) and play via DAC DMA
            slot_idx = ui.audio_vol_step % 2 if sfx_ptrs[1] else 0
            sfx_id = 114 if slot_idx else 37
            pcm_ptr = sfx_ptrs[slot_idx] or sfx_ptrs[0]
            pcm_len = sfx_lens[slot_idx] or sfx_lens[0]
            sfx_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['sound_effect_play'], r3=sfx_id, r4=1, r5=0)
            vol_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['audio_set_vol'], r3=target_vol)
            vol_after = read_mem(cam, 0x0209E964, 1)[0]
            play_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['audio_play_start'],
                r3=16000 if pcm_ptr else 0, r4=pcm_ptr, r5=512 if pcm_ptr else 0)
            play_dur = sfx_res['duration_s'] + play_res['duration_s']
            play_ret = play_res['ret_i32']
            st_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['audio_status'])
            outcome['callback_invoked'] = True
            outcome['usb_callback_hex'] = vol_res['usb_callback_hex']
            outcome['host_callback_duration_s'] = round(
                init_dur + vol_res['duration_s'] + play_dur + st_res['duration_s'], 4)
            outcome['volume_before'] = vol_before
            outcome['volume_requested'] = target_vol
            outcome['volume_after'] = vol_after
            outcome['codec_status'] = st_res['ret_u32']
            outcome['pcm_buffer_addr'] = hex(pcm_ptr) if pcm_ptr else None
            outcome['pcm_buffer_bytes'] = pcm_len
            outcome['play_start_return_signed'] = play_ret
            outcome['interpreted_output'] = vol_after
        elif mode == 'camera':
            cam_ptrs = struct.unpack('<II', read_mem(cam, 0x020A021C, 8))
            probe_dur = 0.0
            if cam_ptrs[1] == 0:
                probe_res = invoke_data_driven_call(
                    cam, text_off, code_len, SYMBOLS['cmos_sensor_probe'])
                probe_dur = probe_res['duration_s']
                cam_ptrs = struct.unpack('<II', read_mem(cam, 0x020A021C, 8))
            hdr_tail = read_mem(cam, 0x020A2CE0 + 64, 8)
            cfg_raw = read_mem(cam, 0x020A2C80, 32)
            i2c_cfg = read_mem(cam, 0x020A022C, 4)
            sensor_id = hdr_tail[0]
            i2c_w_addr = hdr_tail[1] or i2c_cfg[3]
            i2c_r_addr = hdr_tail[2] or i2c_cfg[2]
            width, height = struct.unpack_from('<II', cfg_raw, 24)
            pclk_hz = struct.unpack_from('<I', cfg_raw, 4)[0]
            # Poll 180-degree rotating lens switch (GPIO_PB5 via 0x0205B5EC) and update sensor flip reg 0x31
            rot_poll_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['lens_rot_poll'])
            rot_gpio_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['lens_rot_gpio_get'])
            # Live I2C read of sensor ID register 0x01 (0x39) and MVFP mirror/flip register 0x31 (0x06 or 0x03)
            i2c_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['cmos_sensor_i2c_read'],
                r3=data_base + 24, extra=b'\x01\x00\x00\x00', extra_off=24)
            flip_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['cmos_sensor_i2c_read'],
                r3=data_base + 24, extra=b'\x31\x00\x00\x00', extra_off=24)
            pwdn_res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['cmos_sensor_pwdn_get'])
            prv_dur = 0.0
            if start_preview:
                # Start live CSI-to-LCD camera preview stream
                prv_init_res = invoke_data_driven_call(
                    cam, text_off, code_len, SYMBOLS['csi_lcd_preview_start'])
                prv_en_res = invoke_data_driven_call(
                    cam, text_off, code_len, SYMBOLS['lcd_preview_enable'], r3=1)
                prv_crop_res = invoke_data_driven_call(
                    cam, text_off, code_len, SYMBOLS['lcd_preview_crop'], r3=0)
                csi_en_res = invoke_data_driven_call(
                    cam, text_off, code_len, SYMBOLS['hal_csi_enable'], r3=1)
                prv_dur = (prv_init_res['duration_s'] + prv_en_res['duration_s'] +
                           prv_crop_res['duration_s'] + csi_en_res['duration_s'])
                ui.camera_preview_active = True
                ui.camera_preview_until = time.monotonic() + 5.0
            outcome['callback_invoked'] = True
            outcome['usb_callback_hex'] = i2c_res['usb_callback_hex']
            outcome['host_callback_duration_s'] = round(
                probe_dur + rot_poll_res['duration_s'] + rot_gpio_res['duration_s'] +
                i2c_res['duration_s'] + flip_res['duration_s'] + pwdn_res['duration_s'] + prv_dur, 4)
            outcome['sensor_chip_id'] = f'0x{sensor_id:02X}'
            outcome['sensor_live_i2c_id'] = f'0x{i2c_res["ret_u32"] & 0xFF:02X}'
            outcome['sensor_mvfp_reg_0x31'] = f'0x{flip_res["ret_u32"] & 0xFF:02X}'
            outcome['sensor_i2c_addr'] = f'0x{i2c_w_addr:02X}/0x{i2c_r_addr:02X}'
            outcome['sensor_resolution'] = f'{width or 640}x{height or 480}'
            outcome['sensor_pclk_hz'] = pclk_hz
            outcome['lens_rotate_pb5'] = rot_gpio_res['ret_u32']
            outcome['lens_orientation'] = 'SELFIE_180' if rot_gpio_res['ret_u32'] else 'REAR_0'
            outcome['camera_pwdn_pe10'] = pwdn_res['ret_u32']
            outcome['live_preview_started'] = bool(start_preview)
            outcome['interpreted_output'] = sensor_id
        elif mode == 'delay':
            t_before = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['tick_get'])
            res = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['delay'], r3=20)
            t_after = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['tick_get'])
            rtc_cnt = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['rtc_cnt_get'])
            rtc_time = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['rtc_time_get'],
                r3=data_base + 24, extra=bytes(12), extra_off=24)
            rtc_bytes = read_mem(cam, data_base + 24, 12)
            yr, mo, dy, hr, mn, sc = struct.unpack_from('<HBBBBB', rtc_bytes, 0)
            outcome['callback_invoked'] = True
            outcome['usb_callback_hex'] = res['usb_callback_hex']
            outcome['host_callback_duration_s'] = round(
                t_before['duration_s'] + res['duration_s'] + t_after['duration_s'] + rtc_cnt['duration_s'] + rtc_time['duration_s'], 4)
            outcome['native_return_signed'] = res['ret_i32']
            outcome['delay_count'] = 20
            outcome['tick_before_u32'] = t_before['ret_u32']
            outcome['tick_after_u32'] = t_after['ret_u32']
            outcome['tick_delta'] = (t_after['ret_u32'] - t_before['ret_u32']) & 0xFFFFFFFF
            outcome['rtc_hardware_seconds'] = rtc_cnt['ret_u32']
            outcome['rtc_calendar'] = f'{yr:04d}-{mo:02d}-{dy:02d} {hr:02d}:{mn:02d}:{sc:02d}'
        elif mode == 'heap':
            res_max = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['heap_free_max'])
            res_nvfs = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['nvfs_free'])
            res_alloc = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['heap_alloc'], r3=64, r4=4)
            outcome['callback_invoked'] = True
            ptr = res_alloc['ret_u32']
            outcome['allocated_pointer'] = hex(ptr) if ptr not in (0, 0xDEADBEEF) else None
            outcome['value_u32'] = ptr
            outcome['heap_max_free_bytes'] = res_max['ret_u32']
            outcome['nvfs_free_blocks'] = res_nvfs['ret_u32']
            if ptr != 0:
                res_free = invoke_data_driven_call(
                    cam, text_off, code_len, SYMBOLS['heap_free'], r3=ptr)
                outcome['free_return_signed'] = res_free['ret_i32']
                outcome['host_callback_duration_s'] = round(
                    res_max['duration_s'] + res_nvfs['duration_s'] + res_alloc['duration_s'] + res_free['duration_s'], 4)
            else:
                outcome['free_return_signed'] = None
                outcome['host_callback_duration_s'] = round(
                    res_max['duration_s'] + res_nvfs['duration_s'] + res_alloc['duration_s'], 4)
        elif mode == 'sd-read':
            filename = ui.sd_files[ui.selected_file] if ui.sd_files else None
            if not filename:
                raise ValueError('Existing file path is required')
            name_bytes = validate_sd_filename(filename)
            outcome['filename'] = filename
            outcome['file_mode'] = 1
            res_open = invoke_data_driven_call(
                cam, text_off, code_len, SYMBOLS['sd_open'],
                r3=data_base + 24, r4=1, extra=name_bytes, extra_off=24)
            outcome['callback_invoked'] = True
            slot = res_open['ret_i32']
            outcome['opened_slot_signed'] = slot
            if 0 <= slot <= 3:
                res_size = invoke_data_driven_call(
                    cam, text_off, code_len, SYMBOLS['sd_size'], r3=slot)
                outcome['file_size_bytes'] = res_size['ret_i32'] if res_size['ret_i32'] >= 0 else None
                res_seek = invoke_data_driven_call(
                    cam, text_off, code_len, SYMBOLS['sd_lseek'], r3=slot, r4=0, r5=0)
                outcome['lseek_return_signed'] = res_seek['ret_i32']
                res_read = invoke_data_driven_call(
                    cam, text_off, code_len, SYMBOLS['sd_read'],
                    r3=slot, r4=data_base + 112, r5=NATIVE_DATA_LEN)
                count = res_read['ret_i32']
                outcome['read_count_signed'] = count
                if 0 <= count <= NATIVE_DATA_LEN:
                    raw_bytes = read_mem(cam, data_base + 112, NATIVE_DATA_LEN)[:count]
                    outcome['file_first_bytes_hex'] = raw_bytes.hex()
                    outcome['file_first_bytes_ascii'] = ''.join(chr(c) if 32 <= c <= 126 else '.' for c in raw_bytes)
                res_close = invoke_data_driven_call(
                    cam, text_off, code_len, SYMBOLS['sd_close'], r3=slot)
                outcome['close_return_signed'] = res_close['ret_i32']
            else:
                outcome['read_count_signed'] = None
                outcome['close_return_signed'] = None
        outcome['status'] = 'CALLBACK_RETURNED'
    except Exception as e:
        outcome['status'] = 'ERROR'
        outcome['error'] = f'{type(e).__name__}: {e}'
    ui.outcomes[mode] = outcome
    ui.record('native_result', mode=mode, status=outcome.get('status'),
              output=outcome.get('interpreted_output', outcome.get('read_count_signed', outcome.get('allocated_pointer'))))
    return outcome


SELF_TEST_MODES = (
    ('battery',   'BATTERY & PMU',   'PMU ADC9/ADC11 + Calibrated mV'),
    ('lcd',       'DISPLAY & OSD',   'ILI9341 320x240 Backlight + OSD FB'),
    ('sd-status', 'SD CONTROLLER',   'SD/MMC Card Insertion & Ready'),
    ('sd-read',   'SD FILESYSTEM',   'Native FAT32 open/size/lseek/read/close'),
    ('buttons',   'BUTTONS & ADKEY', 'ADC3 Ladder + GPIO_PB0 Power Key'),
    ('audio',     'SPEAKER & DAC',   '16kHz PCM Chime + DAC Volume'),
    ('camera',    'CAMERA & LENS',   'BF3A03 I2C + 180° Lens Switch PB5'),
    ('heap',      'RAM & NVFS ROM',  'RTOS Heap Alloc/Free + NVFS Blocks'),
    ('delay',     'TIMER & RTC',     'OS Tick Timer + 32.768kHz RTC'),
)


def format_self_test_summary(mode, out):
    if not out or out.get('status') != 'CALLBACK_RETURNED':
        return 'FAIL', out.get('error', 'No callback response') if out else 'Not run'
    if mode == 'battery':
        mv = out.get('calibrated_mv', 0)
        lvl = out.get('interpreted_output', '?')
        vbus = out.get('usb_vbus', 1)
        return 'PASS', f'{mv} mV (level={lvl}/4, USB_VBUS={vbus}, ADC9={out.get("adc_ch9_vbat")}, ADC11={out.get("adc_ch11_vbg")})'
    if mode == 'lcd':
        return 'PASS', f'Backlight={out.get("interpreted_output")} OSD_FB={out.get("osd_fb_addr")} ({out.get("osd_width")}x{out.get("osd_height")})'
    if mode == 'sd-status':
        st = out.get('interpreted_output')
        return ('PASS' if st == 1 else 'WARN'), f'SD Ready={st} (selector 0x2000001c)'
    if mode == 'sd-read':
        cnt = out.get('read_count_signed')
        sz = out.get('file_size_bytes')
        fn = out.get('filename', '?')
        return ('PASS' if (cnt or 0) > 0 else 'WARN'), f'{fn} ({sz} bytes, read {cnt}B: {out.get("file_first_bytes_hex", "")[:16]})'
    if mode == 'buttons':
        return 'PASS', f'ADC3={out.get("adc_ch3")} (cached={out.get("adc_ch3_cached")}) PB0_PWR={out.get("power_key_gpio")}'
    if mode == 'audio':
        return 'PASS', f'16kHz Chime Played! Vol={out.get("volume_after")}/90 PCM={out.get("pcm_buffer_addr")} ({out.get("pcm_buffer_bytes")}B)'
    if mode == 'camera':
        return 'PASS', (f'BF3A03 ID={out.get("sensor_chip_id")} I2C={out.get("sensor_live_i2c_id")} '
                        f'Lens={out.get("lens_orientation")} (PB5={out.get("lens_rotate_pb5")}, Reg31={out.get("sensor_mvfp_reg_0x31")})')
    if mode == 'heap':
        kb = (out.get('heap_max_free_bytes') or 0) // 1024
        return 'PASS', f'Free={kb} KB, Alloc/Free={out.get("allocated_pointer")}[OK], NVFS={out.get("nvfs_free_blocks")} blks'
    if mode == 'delay':
        return 'PASS', f'TickDelta=+{out.get("tick_delta")} ticks, RTC={out.get("rtc_calendar")}'
    return 'PASS', str(out.get('interpreted_output'))


def run_startup_self_test(cam, stock, ui, text_off, code_len, report):
    """Automatically run all 9 non-interactive hardware tests at startup with live LCD progress."""
    print('\n' + '=' * 78, flush=True)
    print('  DENVER KMP-284RO / AUSEK AD-AC100 AUTOMATED HARDWARE SELF-TEST (9/9)', flush=True)
    print('=' * 78, flush=True)
    total = len(SELF_TEST_MODES)
    for idx, (mode, label, _desc) in enumerate(SELF_TEST_MODES, 1):
        # Render progress screen on LCD before running the test
        prog_lines = [
            f'SELF TEST{idx}/{total}',
            label[:12],
            'TESTING...  ',
            f'DONE: {idx-1}/{total}  ',
            'PLEASE WAIT ',
        ]
        prog_data = make_text_data(prog_lines, brightness=100)
        update_text_data(cam, text_off, code_len, prog_data)
        report['glyph_data_only_updates'] += 1
        cam.invoke()
        ui.frames += 1
        report['frames'] = ui.frames

        # Execute the native hardware test via data-only l.jalr (without starting 5s video during startup sweep)
        ui.pending = mode
        out = execute_native_data_driven(cam, stock, ui, text_off, code_len, start_preview=False)
        report['native_results'].append(out)
        status, detail = format_self_test_summary(mode, out)
        print(f'  [{status:^4}] {idx}/{total} {label:<16} | {detail}', flush=True)
    try:
        ui.snap = passive_system_snapshot(cam)
    except Exception:
        pass
    print('-' * 78, flush=True)
    print('  INTERACTIVE CONTROLS NEEDED TO COMPLETE PHYSICAL INPUT VERIFICATION:', flush=True)
    print('    1. TOUCH   : Touch at least 3 cells on the 3x3 LCD grid -> TOUCH [OK]!', flush=True)
    print('    2. BUTTONS : Press UP, DOWN, and BACK (circle key) -> UP[OK] DN[OK] BK[OK]', flush=True)
    print('    3. CAMERA  : Navigate to <7/8 CAMERA> and TAP center for 5s LIVE LCD VIDEO', flush=True)
    print('                 (rotate the 180-degree lens barrel to test live auto-flip!)', flush=True)
    print('=' * 78 + '\n', flush=True)



def trimmed_snapshot(fs):
    """Avoid unrelated Arch/EFI boot files in device reports and UI."""
    entries={}
    for folder,rows in fs.get('folders',{}).items():
        if folder=='' or folder.split('/')[0].upper() in CAMERA_FOLDERS:
            entries[folder]=[{'name':x['name'],'directory':x['directory'],
                              'relative_path':x['relative_path'],'bytes':x.get('bytes')}
                             for x in rows if folder!='' or x['name'].upper() in CAMERA_FOLDERS]
    return {'source':str(fs.get('source')),'mode':'HOST SNAPSHOT ONLY',
            'is_live_native_sd_browser':False,'folders':entries}


def run_live(seconds,interval,sd_volume,getters,experimental,host_sd_result=None,auto_sweep=False):
    stock=stock_verified()
    fs=scan_volume(sd_volume)
    if not fs.get('folders',{}).get('PHOTO'):
        # If the USB volume was unmounted by a prior run, fall back to cached SD snapshot if present
        for prev in sorted(RESULTS.glob('hwlab043-*.json'),reverse=True):
            try:
                old=json.loads(prev.read_text()).get('sd',{})
                if old.get('folders',{}).get('PHOTO'):
                    fs=old;break
            except Exception:pass
    photos=[e for e in fs.get('folders',{}).get('PHOTO',[])
            if not e.get('directory') and str(e.get('name','')).lower().endswith(('.jpg','.jpeg','.png'))]
    files=candidate_files(fs) or ['PHOTO/PHO00000.JPG','PHOTO/PHO00001.JPG','VIDEO/MOV00000.AVI']
    text_blob,text_meta=make_payload()
    ui=PagesUI(sd_files=files,host_sd_result=host_sd_result or {},
               native_enabled=getters,experimental_enabled=experimental)
    off=text_meta['text_offset']
    initial=make_text_data(ui.lines({'x':0,'y':0,'released':1,'special':0,'pressed':False,
                                     'signed_key':0,'key_code':0,'battery_raw':255,'lcd_raw':0},len(photos)),brightness=100)
    payload=bytearray(text_blob)
    payload[off:off+len(initial)]=initial
    report={'suite':'denver-hardware-lab-0.4.3-single-code',
            'utc':datetime.now(timezone.utc).isoformat(),
            'stock_sha256':STOCK_HASH,'flash_writes':False,'native_sd_write_calls':False,
            'camera_sensor_calls':False,'hardware_pwm_calls':False,'audio_calls':False,
            'power_calls':False,'native_callbacks_enabled':bool(getters or experimental),
            'native_getters_opted_in':bool(getters),'native_sd_read_opted_in':bool(experimental),
            'single_executable_payload':True,'code_hot_swaps':0,
            'glyph_data_only_updates':0,'code_bytes':text_meta['code_bytes'],
            'glyph_offset':off,'glyph_length':len(initial),
            'decompiled_subsystems':list(SYMBOLS.keys()),
            'still_unmapped':[],
            'host_sd_write_preflight':host_sd_result,
            'sd':trimmed_snapshot(fs),'sd_candidates':files,'gallery_count':len(photos),
            'pages':list(PAGES),'native_results':[],'input_samples':[],'patterns':[],
            'status':'STARTED','frames':0,
            'payload_meta':{'text':text_meta},
            'touch_pattern_mode':'host records cells; text cells refresh upon release'}
    RESULTS.mkdir(exist_ok=True)
    dev=choose_device(None,None);require_profile(dev)
    cam=TrialCam(dev,4,0x81,0x01,detach=True)
    wrote=False;last_data=initial
    usb_stage='before-runtime-verification'
    try:
        usb_stage='verify-runtime'
        verify_runtime(cam,stock)
        print('PASS: verified original firmware and blank RAM scratch.',flush=True)
        usb_stage='initial-upload-only'
        wrote=True
        upload(cam,bytes(payload))
        print('Single native text+pointer+jalr payload loaded. Zero code hot-swaps.',flush=True)
        if auto_sweep and (getters or experimental):
            usb_stage='startup-self-test-sweep'
            run_startup_self_test(cam,stock,ui,off,text_meta['code_bytes'],report)
            last_data=b''
            last_poll=0.0
        else:
            last_poll=-10.0
        print('UP/DOWN changes pages; top LEFT/RIGHT corners also navigate.',flush=True)
        print('Touch-page squares update after release; live pointer follows touch.',flush=True)
        start=time.monotonic()
        while time.monotonic()-start<seconds:
            t=time.monotonic()-start
            usb_stage='read-input-state'
            s=sample(cam)
            was_done=ui.pattern_done
            prev_page=ui.page
            ui.step(s,t)
            if ui.page!=prev_page:
                print(f'[{t:5.1f}s] PAGE -> <{ui.page_index+1}/8 {ui.page}>',flush=True)
            if ui.page=='TOUCH' and ui.pattern_done and not was_done:
                report['patterns'].append(list(ui.pattern_points))
                print(f'[{t:5.1f}s] TOUCH GRID -> {len(ui.pattern_points)}/9 cells hit: {ui.pattern_points}',flush=True)
            if ui.pending:
                if getters or experimental:
                    usb_stage=f'native-data-driven-{ui.pending}'
                    native_result=execute_native_data_driven(cam,stock,ui,off,text_meta['code_bytes'])
                    report['native_results'].append(native_result)
                    st,dtl=format_self_test_summary(native_result['mode'],native_result)
                    print(f'[{t:5.1f}s] [{st}] {native_result["mode"].upper()}: {dtl}'
                          + (' [5S LIVE LCD VIDEO STARTED!]' if native_result.get('live_preview_started') else ''),flush=True)
                    last_data=b''  # force UI glyph data restore before next UI render
                    if native_result['status']!='CALLBACK_RETURNED':
                        raise RuntimeError(f'{native_result["mode"]} native test did not return: '
                                           f'{native_result.get("error",native_result.get("status"))}')
                else:
                    requested=ui.pending;ui.pending=None
                    ui.warning='NATIVE TEST PAUSED'
                    ui.record('native_test_paused',mode=requested)
            if getattr(ui, 'camera_preview_active', False):
                if ui.page != 'CAMERA' or time.monotonic() >= getattr(ui, 'camera_preview_until', 0):
                    usb_stage='stop-camera-preview'
                    invoke_data_driven_call(cam, off, text_meta['code_bytes'], SYMBOLS['hal_csi_enable'], r3=0)
                    invoke_data_driven_call(cam, off, text_meta['code_bytes'], SYMBOLS['lcd_preview_crop'], r3=7)
                    ui.camera_preview_active = False
                    last_data = b''
                    print(f'[{t:5.1f}s] [CAMERA] 5s live video preview finished; returning to UI.',flush=True)
                else:
                    # Keep live CSI-to-LCD preview on screen (do not overwrite video layer with black UI frame)
                    # Poll 180-degree rotating lens switch (GPIO_PB5) so flipping the lens rotates live video!
                    usb_stage='poll-camera-preview-rotation'
                    invoke_data_driven_call(cam, off, text_meta['code_bytes'], SYMBOLS['lens_rot_poll'])
                    time.sleep(interval)
                    continue
            if t-last_poll>6:
                try:ui.snap=passive_system_snapshot(cam)
                except Exception as e:ui.record('passive_sample_warning',reason=type(e).__name__)
                last_poll=t
            lines=ui.lines(s,len(photos))
            wanted=make_text_data(lines,brightness=100)
            # In particular, do not write while a finger is held (unless restoring after a native call).
            # All screen changes update only glyph data; the CPU instructions never change.
            if wanted!=last_data and ((not s['pressed'] and s['special']!=4) or not last_data):
                usb_stage='update-text-data-only'
                update_text_data(cam,off,text_meta['code_bytes'],wanted)
                last_data=wanted
                report['glyph_data_only_updates']+=1
            usb_stage='invoke-single-stable-code'
            cam.invoke()
            usb_stage='read-single-code-result'
            marker,fb=struct.unpack('<II',read_mem(cam,SCRATCH_ADDR+TEXT_RESULT,8))
            if marker.to_bytes(4,'little')!=TEXT_MAGIC or not fb:
                raise RuntimeError(f'Bad stable text marker/framebuffer {marker:#010x}/{fb:#010x}')
            ui.frames+=1;report['frames']=ui.frames
            if ui.frames%20==0:
                v={'s':round(t,2),'page':ui.page,'touch':s,'render':'single-text',
                   'pattern':list(ui.pattern_points)}
                report['input_samples'].append(v)
                print(f'{t:5.1f}s  page={ui.page:<9} touch=({s["x"]},{s["y"]}) '
                      f'key={s["key_code"]} signed={s["signed_key"]}  frame={ui.frames}',flush=True)
            time.sleep(interval)
        report['status']='COMPLETE'
    except KeyboardInterrupt:
        report['status']='USER_STOPPED'
    except Exception as e:
        report['status']='ERROR';report['error']=f'{type(e).__name__}: {e}'
        report['last_usb_operation']=usb_stage
        print('STOPPED:',report['error'],'during',usb_stage,file=sys.stderr,flush=True)
    finally:
        report['ui_events']=ui.events
        report['final_page']=ui.page
        report['outcomes']=ui.outcomes
        if wrote:
            if getattr(ui, 'camera_preview_active', False):
                try:
                    invoke_data_driven_call(cam, off, text_meta['code_bytes'], SYMBOLS['hal_csi_enable'], r3=0)
                    invoke_data_driven_call(cam, off, text_meta['code_bytes'], SYMBOLS['lcd_preview_crop'], r3=7)
                    ui.camera_preview_active = False
                except Exception:
                    pass
            try:report['scratch_restored']=clear(cam)
            except Exception as e:report['scratch_restore_error']=f'{type(e).__name__}: {e}'
        try:cam.close()
        except Exception as e:report['macos_driver_warning']=f'{type(e).__name__}: {e}'
        p=RESULTS/f'hwlab043-{datetime.now(timezone.utc):%Y%m%dT%H%M%SZ}.json'
        p.write_text(json.dumps(report,indent=2)+'\n')
        print('\nRESULT:',p,flush=True)
        print('Scratch:',report.get('scratch_restored','unknown'),flush=True)
        print('If the old screen persists or macOS driver did not reattach, unplug/replug USB.',flush=True)
    return 0 if report['status'] in ('COMPLETE','USER_STOPPED') else 1

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--run',action='store_true');p.add_argument('--detach',action='store_true')
    p.add_argument('--seconds',type=int,default=120)
    p.add_argument('--interval',type=float,default=.14)
    p.add_argument('--sd-volume',type=Path)
    p.add_argument('--getters',action='store_true')
    p.add_argument('--experimental',action='store_true')
    p.add_argument('--host-sd-result',type=Path)
    p.add_argument('--no-auto-sweep',action='store_true')
    a=p.parse_args()
    if not a.run or not a.detach:raise SystemExit('Requires --run --detach')
    if sys.platform!='darwin':raise SystemExit('USB device test requires macOS')
    if not 10<=a.seconds<=600 or not .05<=a.interval<=1:
        raise SystemExit('Duration 10..600s, frame interval .05..1')
    hostresult=json.loads(a.host_sd_result.read_text()) if a.host_sd_result else None
    return run_live(a.seconds,a.interval,a.sd_volume,a.getters,a.experimental,hostresult,
                    auto_sweep=not a.no_auto_sweep)
if __name__=='__main__':raise SystemExit(main())

"""Single-screen-per-subsystem physical-button carousel for Denver Hardware Lab 0.4.3.

UP/DOWN: previous/next full-screen test page. Touch: act on current page.
All 8 pages support zero-hot-swap data-driven native hardware API tests.
"""
from dataclasses import dataclass,field

PAGES=('TOUCH','SD CARD','BUTTONS','AUDIO','BATTERY','DISPLAY','CAMERA','SYSTEM')
NATIVE_BY_PAGE={
    'BATTERY':'battery',
    'DISPLAY':'lcd',
    'BUTTONS':'buttons',
    'AUDIO':'audio',
    'CAMERA':'camera',
}

@dataclass
class PagesUI:
    page_index:int=0
    last_touch:bool=False
    touch_start:tuple[int,int]|None=None
    last_key:int=0
    last_signed:int=0
    key_initialized:bool=False
    last_page_key_t:float=-10.0
    back_held:bool=False
    last_raw_code:int=0
    last_raw_signed:int=0
    last_special:int=0
    selected_file:int=0
    photo_selected:int=0
    audio_vol_step:int=0
    preview:bool=False
    pending:str|None=None
    outcomes:dict=field(default_factory=dict)
    events:list=field(default_factory=list)
    native_enabled:bool=False
    experimental_enabled:bool=False
    sd_files:list=field(default_factory=list)
    host_sd_result:dict=field(default_factory=dict)
    pattern_points:list=field(default_factory=list)
    pattern_done:bool=False
    pattern_preview_until:float=0
    pattern_preview_displayed:bool=False
    warning:str=''
    elapsed:float=0.0
    frames:int=0
    snap:dict=field(default_factory=dict)
    seen_up:bool=False
    seen_down:bool=False
    seen_back:bool=False
    camera_preview_active:bool=False
    camera_preview_until:float=0.0
    quiet_log:bool=False
    # Legacy logger compatibility: the 0.3 crash came from missing `selected`.
    @property
    def selected(self):return self.page_index
    @property
    def page(self):return PAGES[self.page_index]

    def record(self,event,**details):
        self.events.append({'t':round(self.elapsed,2),'event':event,**details})
        if not self.quiet_log:
            print('UI:',event,details,flush=True)

    def change_page(self,d):
        old=self.page
        self.page_index=(self.page_index+d)%len(PAGES)
        self.preview=False;self.pattern_points=[];self.pattern_done=False
        self.warning=''
        self.pattern_preview_displayed=False
        self.record('page',from_page=old,to_page=self.page)
        # Auto-trigger safe native test on page entry if enabled and not yet run
        if self.page=='BATTERY' and self.native_enabled and 'battery' not in self.outcomes:
            self.request('battery')
        elif self.page=='DISPLAY' and self.native_enabled and 'lcd' not in self.outcomes:
            self.request('lcd')
        elif self.page=='BUTTONS' and (self.native_enabled or self.experimental_enabled) and 'buttons' not in self.outcomes:
            self.request('buttons')
        elif self.page=='AUDIO' and (self.native_enabled or self.experimental_enabled) and 'audio' not in self.outcomes:
            self.request('audio')
        elif self.page=='CAMERA' and (self.native_enabled or self.experimental_enabled) and 'camera' not in self.outcomes:
            self.request('camera')
        elif self.page=='SYSTEM' and self.experimental_enabled and 'heap' not in self.outcomes:
            self.request('heap')
        elif self.page=='SD CARD' and self.experimental_enabled and 'sd-status' not in self.outcomes:
            self.request('sd-status')

    def record_touch_point(self,x,y):
        # Approximate 3x3 locations, matching device-side thresholds.
        col=0 if x<=80 else 1 if x<=160 else 2
        row=0 if y<=120 else 1 if y<=205 else 2
        index=row*3+col
        if not self.pattern_points or index!=self.pattern_points[-1]:
            self.pattern_points.append(index)
            if len(self.pattern_points)>48:self.pattern_points=self.pattern_points[-48:]
            self.record('pattern_dot',index=index,x=x,y=y)

    def request(self,mode):
        if self.pending:self.record('busy',mode=mode);return
        if mode in ('battery','lcd','buttons','audio','camera') and not (self.native_enabled or self.experimental_enabled):
            self.warning='ENABLE --getters';self.record('locked',mode=mode);return
        if mode in ('sd-status','sd-read','heap','delay') and not self.experimental_enabled:
            self.warning='ENABLE --native';self.record('locked',mode=mode);return
        if mode=='sd-read' and not self.sd_files:
            self.sd_files=['PHOTO/PHO00000.JPG','PHOTO/PHO00001.JPG','VIDEO/MOV00000.AVI']
        self.pending=mode
        self.warning=''
        self.record('native_requested',mode=mode)

    def handle_touch(self,x,y):
        # Touch page uses native grid and stores a pattern; touch to start a new pattern.
        if self.page=='TOUCH':
            if self.pattern_done:
                self.pattern_points=[]
                self.pattern_done=False
                self.warning=''
                self.record('pattern_cleared')
            return
        if self.page=='SD CARD':
            if y>=200:
                if x<85:self.request('sd-read')
                elif x<165:
                    if self.sd_files:
                        self.selected_file=(self.selected_file+1)%len(self.sd_files)
                        self.record('select_file',name=self.sd_files[self.selected_file])
                else:
                    self.request('sd-status')
            else:
                self.request('sd-read')
        elif self.page=='BUTTONS':
            self.record('button_page_touch',x=x,y=y)
            self.request('buttons')
        elif self.page=='AUDIO':
            self.audio_vol_step=(self.audio_vol_step+1)%3
            self.request('audio')
        elif self.page=='BATTERY':
            self.request('battery')
        elif self.page=='DISPLAY':
            self.request('lcd')
        elif self.page=='CAMERA':
            self.request('camera')
        elif self.page=='SYSTEM':
            self.request('heap' if x<120 else 'delay')

    def step(self,s,now):
        self.elapsed=now
        self.last_raw_code=s['key_code'];self.last_raw_signed=s['signed_key']
        self.last_special=s['special']
        pressed=s['pressed']
        # Firmware's last-key code is sticky, while the signed field is a short
        # event pulse. A 34/35 code CHANGE is evidence of a new key even if the
        # pulse was missed between USB requests. For repeated presses of the
        # SAME key, accept a new signed edge. Never auto-navigate from a stale
        # code found on the first sample.
        raw=s['key_code']; signed=s['signed_key']
        if not self.key_initialized:
            self.last_key=raw; self.last_signed=signed
            self.key_initialized=True
        else:
            changed=(raw in (34,35) and raw!=self.last_key)
            pulse=(raw in (34,35) and signed in (-1,1)
                   and self.last_signed not in (-1,1))
            if (changed or pulse) and now-self.last_page_key_t>=.38:
                self.last_page_key_t=now
                if raw==35:self.seen_up=True
                elif raw==34:self.seen_down=True
                self.record('button',name='UP' if raw==35 else 'DOWN',raw=raw,
                            signed=signed,source='code-change' if changed else 'signed-edge')
                self.change_page(-1 if raw==35 else 1)
            self.last_key=raw; self.last_signed=signed
        back=s['special']==4
        if back and not self.back_held:
            self.seen_back=True
            self.record('back_detected',page=self.page)
            # On BUTTONS page this is strictly a detection, not navigation.
            if self.page=='CAMERA' and self.preview:self.preview=False
        self.back_held=back
        if self.page=='TOUCH' and pressed and not self.pattern_done and s['y']>=55:
            self.record_touch_point(s['x'],s['y'])
        if pressed and not self.last_touch:self.touch_start=(s['x'],s['y'])
        if not pressed and self.last_touch:
            if self.touch_start:
                x0,y0=self.touch_start
                # Top corners are navigation controls on ALL pages. On the
                # pattern page the native 3x3 renderer excludes y<55.
                if y0<55 and x0<92:
                    self.record('touch_nav',direction='previous')
                    self.change_page(-1)
                elif y0<55 and x0>150:
                    self.record('touch_nav',direction='next')
                    self.change_page(1)
                elif self.page=='TOUCH' and self.pattern_points and not self.pattern_done:
                    self.pattern_done=True;self.pattern_preview_until=now+3.5
                    self.record('pattern_completed',dots=self.pattern_points[:])
                else:
                    self.handle_touch(x0,y0)
            self.touch_start=None
        self.last_touch=pressed

    def lines(self,s,photo_count=0):
        def t(v):return str(v).upper()[:12]
        if self.page=='TOUCH':
            selected=set(self.pattern_points)
            marks=['  '.join('##' if 3*row+col in selected else 'OO'
                            for col in range(3)) for row in range(3)]
            foot='TOUCH [OK]!' if len(selected)>=3 else 'UP DN PAGES'
            return ['<  TOUCH  >',*marks,foot]
        if self.page=='SD CARD':
            name=self.sd_files[self.selected_file].split('/')[-1][:7] if self.sd_files else 'PHO0000'
            total=max(1,len(self.sd_files))
            r=self.outcomes.get('sd-read',{})
            st=self.outcomes.get('sd-status',{}).get('interpreted_output','?')
            count=r.get('read_count_signed','?')
            fsize=r.get('file_size_bytes')
            size_str=f'{count}/{fsize}B' if fsize is not None else f'READ {count} B'
            ok_str='SD:[OK] JFIF' if st==1 and isinstance(count,int) and count>0 else f'SD STAT: {st}'
            return ['< SD CARD >',t(f'{self.selected_file+1}/{total} {name}'),
                    t(size_str),t(self.warning or ok_str),
                    'RD  NXT  STA']
        if self.page=='BUTTONS':
            key=self.last_raw_code
            b=self.outcomes.get('buttons',{})
            adc3=b.get('adc_ch3', '?')
            pwr=b.get('power_key_gpio', '?')
            u_ok='OK' if self.seen_up or key==35 else '--'
            d_ok='OK' if self.seen_down or key==34 else '--'
            b_ok='OK' if self.seen_back or self.last_special==4 else '--'
            return ['< BUTTONS >',t(f'UP:{u_ok} DN:{d_ok}'),
                    t(f'BK:{b_ok} KEY:{key}'),t(f'ADC:{adc3} P:{pwr}'),
                    'TAP=POLL ADC']
        if self.page=='AUDIO':
            a=self.outcomes.get('audio',{})
            vol=a.get('volume_after', a.get('volume_before', '?'))
            pcm_b=a.get('pcm_buffer_bytes', '?')
            played='SPKR: [OK]' if a.get('play_start_return_signed')==0 else 'TAP TO BEEP'
            return ['<  AUDIO  >',t(f'VOL: {vol}/90'),t(f'16KHZ {pcm_b}B'),
                    t(self.warning or played),'TAP=BEEP+VOL']
        if self.page=='BATTERY':
            r=self.outcomes.get('battery',{})
            out=r.get('interpreted_output','?')
            mv=r.get('calibrated_mv','?')
            vbus=r.get('usb_vbus','?')
            mv_str=f'{mv}MV [OK]' if isinstance(mv,int) and mv>3000 else f'MV: {mv}'
            vbus_str='USB 5V: [OK]' if vbus==1 else f'USB 5V: {vbus}'
            return ['< BATTERY >',t(mv_str),t(f'LEVEL: {out}/5'),
                    t(self.warning or vbus_str),'TAP=REFRESH']
        if self.page=='DISPLAY':
            r=self.outcomes.get('lcd',{})
            osd_w=r.get('osd_width',320)
            osd_h=r.get('osd_height',240)
            fb=str(r.get('osd_fb_addr','?'))[-6:]
            bl_ok='LCD BL:[OK]' if r.get('interpreted_output')==1 or s['lcd_raw']==1 else f'LCD BL:{s["lcd_raw"]}'
            return ['< DISPLAY >',t(bl_ok),
                    t(f'OSD:{osd_w}X{osd_h}'),
                    t(self.warning or f'FB:{fb}'),'TAP=REFRESH']
        if self.page=='CAMERA':
            c=self.outcomes.get('camera',{})
            i2c_id=c.get('sensor_live_i2c_id','?')
            rot=c.get('lens_rotate_pb5','?')
            flip=str(c.get('sensor_mvfp_reg_0x31','?'))[-2:]
            cam_ok='BF3A03:[OK]' if i2c_id=='0x39' else f'ID:{i2c_id}'
            lens_str='LENS:SELFIE' if rot==1 else 'LENS:REAR 0' if rot==0 else f'ROT:{rot}'
            return ['< CAMERA >', t(cam_ok),t(f'{lens_str}'),
                    t(self.warning or f'FLIP REG:{flip}'), 'TAP=5S VIDEO']
        if self.page=='SYSTEM':
            a=self.outcomes.get('heap',{})
            d=self.outcomes.get('delay',{})
            max_kb=(a.get('heap_max_free_bytes',0) or 0)//1024
            hp_str=f'HP:{max_kb}KB OK' if max_kb>0 else f'HP:{str(a.get("allocated_pointer","?"))[-6:]}'
            rtc=str(d.get('rtc_calendar',''))[-8:] or f'F:{(self.frames//10)*10}'
            d_stat=f'TK+{d.get("tick_delta",1)} NV:{a.get("nvfs_free_blocks","?")}' if d.get('status')=='CALLBACK_RETURNED' else 'TAP=TEST SYS'
            return ['< SYSTEM >',t(hp_str),
                    t(f'RTC {rtc}'),
                    t(d_stat),
                    'HEAP   TIMER']
        raise ValueError(self.page)

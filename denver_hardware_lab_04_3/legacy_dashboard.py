#!/usr/bin/env python3
"""Denver unified RAM-only hardware lab: verified UI plus strictly gated peripherals."""
from __future__ import annotations
import argparse, hashlib, json, os, struct, sys, time
from dataclasses import dataclass,field
from datetime import datetime,timezone
from pathlib import Path

from payload import make_payload,make_text_data,RESULT_OFF,DATA_LEN,EXTRA_LEN,MAGIC,TOUCH,KEY
from gallery_payload import make_gallery_payload,image_to_bits,MAGIC as GALLERY_MAGIC
from denver_ram_hello_trial import (SCRATCH_ADDR,SCRATCH_OFFSET,PAYLOAD_SIZE,MAX_CHUNK,
                                    TrialCam,read_mem,verify_runtime)
from denver_usb_ram_readonly_probe import (STOCK_BYTES,STOCK_HASH,choose_device,memory_read_cdb)

ROOT=Path(__file__).resolve().parent
STOCK=ROOT.parent / 'denver-kmp284-flash-pass1.bin'
RESULTS=ROOT/'results'
PAGES=('SYSTEM','DISPLAY','SD FILES','GALLERY','CAMERA','INPUT',
       'BATTERY','STORAGE','AUDIO','LIGHTS','MEMORY','CLOCK','POWER','INDEX')

# Only these hardware actions have been demonstrated in a custom RAM callback.
# Everything else remains read-only / status-only, never treated as callable.
HARDWARE_ACTIONS = {'touch_input': True, 'key_input': True, 'graphics': True,
                    'pwm_brightness': False, 'sd_native_files': False,
                    'camera_capture': False, 'audio_io': False,
                    'led_control': False, 'power_control': False}
BATTERY_CACHE=0x0208BAA0
SD_STATE=0x0209EC20
FILE_CONTEXTS=0x020A05E8
FILE_SLOT_SIZE=560
MAX_ENTRIES=400
MAX_PHOTOS=64
MAX_PHOTO_BYTES=15_000_000


def require_profile(dev):
    seen=[]
    for itf in dev.get_active_configuration():
        if (itf.bInterfaceClass,itf.bInterfaceSubClass,itf.bInterfaceProtocol)!=(8,6,80):continue
        ins=[e.bEndpointAddress for e in itf if(e.bEndpointAddress&0x80) and (e.bmAttributes&3)==2]
        outs=[e.bEndpointAddress for e in itf if not(e.bEndpointAddress&0x80) and (e.bmAttributes&3)==2]
        if len(ins)==len(outs)==1:seen.append((itf.bInterfaceNumber,ins[0],outs[0]))
    if seen!=[(4,0x81,0x01)]:raise RuntimeError(f'Unexpected USB profile: {seen}')


def scan_volume(volume:Path|None):
    """Metadata-only snapshot while macOS has the volume mounted, before USB detach."""
    snapshot={'source':str(volume) if volume else None,'mode':'HOST SNAPSHOT ONLY',
              'is_live_native_sd_browser':False,'folders':{'':[]},'entries_total':0,'errors':[]}
    if volume is None:return snapshot
    volume=volume.expanduser()
    if not str(volume).startswith('/Volumes/') or not volume.is_dir():
        raise ValueError('SD path must be an existing /Volumes/<name> directory on macOS')
    volume=volume.resolve()
    todo=[('',0)]
    while todo and snapshot['entries_total']<MAX_ENTRIES:
        rel,depth=todo.pop(0)
        cur=volume/rel
        rows=[]
        try:
            with os.scandir(cur) as it:
                items=list(it)
            for item in sorted(items,key=lambda e:(not e.is_dir(follow_symlinks=False),e.name.casefold())):
                if item.name.startswith('.') or item.is_symlink():continue
                if item.name.lower()=='destbin.bin':continue
                if snapshot['entries_total']>=MAX_ENTRIES:break
                try:
                    st=item.stat(follow_symlinks=False)
                    isdir=item.is_dir(follow_symlinks=False)
                    isfile=item.is_file(follow_symlinks=False)
                except OSError as e:
                    snapshot['errors'].append(f'{rel}/{item.name}: {e}');continue
                if not (isdir or isfile):continue
                rpath=('/'.join((rel,item.name))).lstrip('/')
                rows.append({'name':item.name,'relative_path':rpath,'directory':isdir,
                             'bytes':None if isdir else st.st_size})
                snapshot['entries_total']+=1
                if isdir and depth<3:todo.append((rpath,depth+1))
            snapshot['folders'][rel]=rows
        except OSError as e:
            snapshot['errors'].append(f'{rel}: {e}')
            snapshot['folders'][rel]=[]
    return snapshot


def sample(cam):
    touch=read_mem(cam,TOUCH,32)
    key=read_mem(cam,KEY,24)
    battery=read_mem(cam,BATTERY_CACHE,8)
    x,y=struct.unpack_from('<II',touch,12)
    released,special=struct.unpack_from('<II',touch,24)
    signed,code=struct.unpack_from('<iI',key,4)
    return {'x':x,'y':y,'released':released,'special':special,
            'pressed':released==0 and special in (1,2) and x<240 and y<320,
            'signed_key':signed,'key_code':code,
            'battery_cached_bucket':battery[0],
            'lcd_cached_gpio':struct.unpack_from('<I',battery,4)[0]}

def passive_system_snapshot(cam):
    """READ ONLY. Raw firmware state is not interpreted as a validated API."""
    sd=read_mem(cam,SD_STATE,32)
    slots=[]
    for i in range(4):
        slots.append(read_mem(cam,FILE_CONTEXTS+i*FILE_SLOT_SIZE,4).hex())
    return {'sd_driver_first_32_bytes_hex':sd.hex(),
            'sd_driver_first_word_u32':struct.unpack_from('<I',sd,0)[0],
            'file_slot_first_4_bytes_hex':slots,
            'file_slot_meaning_verified':False,
            'sd_native_mounted_by_homebrew':False}


def load_photo_previews(snapshot, volume:Path|None):
    """Create in-memory thumbnails from real mounted SD photos before detaching USB.

    It never accesses native FAT or the sensor and it never writes image files.
    """
    photos=[]
    if volume is None:return photos
    base=volume.expanduser().resolve()
    for entries in snapshot['folders'].values():
        for entry in entries:
            if len(photos)>=MAX_PHOTOS:return photos
            if entry['directory']:continue
            if Path(entry['name']).suffix.casefold() not in ('.jpg','.jpeg','.png','.bmp'):continue
            if not isinstance(entry['bytes'],int) or not 0<entry['bytes']<=MAX_PHOTO_BYTES:continue
            try:
                item=base / entry['relative_path']
                if not item.resolve().is_relative_to(base):continue
                bits=image_to_bits(item.read_bytes())
                photos.append({'name':entry['name'], 'relative_path':entry['relative_path'],
                               'bytes':entry['bytes'], 'bits':bits})
            except Exception as exc:
                snapshot['errors'].append(f"Preview skipped {entry['relative_path']}: {type(exc).__name__}: {exc}")
    return photos

@dataclass
class State:
    page:int=0
    dim:int=85
    folder:str=''
    selected:int=0
    file_details:dict|None=None
    gallery_selected:int=0
    photo_preview:bool=False
    last_touch:bool=False
    last_back:bool=False
    key_edge:int=0
    last_key_ts:float=0
    events:list=field(default_factory=list)
    error:str=''
    menu_selected:int=0
    system:dict=field(default_factory=dict)
    elapsed_s:float=0.0
    frame_count:int=0

    def log(self,action,**kwargs):
        event={'time':datetime.now(timezone.utc).isoformat(),'action':action,**kwargs}
        self.events.append(event)
        print('TOUCH UI:',action,kwargs if kwargs else '',flush=True)

    def entries(self,snapshot):return snapshot['folders'].get(self.folder,[])

    def gallery_move(self,photos,delta):
        if not photos:return
        before=self.gallery_selected
        self.gallery_selected=max(0,min(len(photos)-1,self.gallery_selected+delta))
        if before!=self.gallery_selected:
            self.log('gallery_select',index=self.gallery_selected,
                     name=photos[self.gallery_selected]['name'])

    def menu_move(self,delta):
        self.menu_selected=max(0,min(len(PAGES)-2,self.menu_selected+delta))
        self.log('index_select',page=PAGES[self.menu_selected],index=self.menu_selected)

    def do_prev(self,snapshot,photos):
        if self.file_details:self.file_details=None;self.log('file_details_close');return
        if self.page==13:self.menu_move(-1)
        elif self.page==1:self.dim=max(0,self.dim-10);self.log('software_dim_change',percent=self.dim)
        elif self.page==2:self.selected=max(0,self.selected-1);self.log('sd_select',index=self.selected)
        elif self.page==3:self.gallery_move(photos,-1)
        else:self.page=(self.page-1)%len(PAGES);self.log('page',name=PAGES[self.page])

    def do_next(self,snapshot,photos):
        if self.file_details:self.file_details=None;return
        if self.page==13:self.menu_move(+1)
        elif self.page==1:self.dim=min(100,self.dim+10);self.log('software_dim_change',percent=self.dim)
        elif self.page==2:
            self.selected=min(max(0,len(self.entries(snapshot))-1),self.selected+1)
            self.log('sd_select',index=self.selected)
        elif self.page==3:self.gallery_move(photos,+1)
        else:self.page=(self.page+1)%len(PAGES);self.log('page',name=PAGES[self.page])

    def do_right(self,snapshot,photos):
        if self.file_details:self.file_details=None;self.log('file_details_close');return
        if self.page==2:
            entries=self.entries(snapshot)
            if not entries:self.log('sd_browser_empty');return
            picked=entries[min(self.selected,len(entries)-1)]
            if picked['directory']:
                self.folder=picked['relative_path'];self.selected=0
                self.log('sd_enter_folder',folder=self.folder)
            else:
                self.file_details=picked;self.log('file_details_open',name=picked['name'],bytes=picked['bytes'])
        elif self.page==3:
            if not photos:self.log('gallery_empty');return
            self.photo_preview=not self.photo_preview
            self.log('gallery_open' if self.photo_preview else 'gallery_close',
                     name=photos[self.gallery_selected]['name'])
        elif self.page==4:
            self.page=3;self.log('camera_to_gallery')
        elif self.page==13:
            self.page=self.menu_selected
            self.log('index_open',page=PAGES[self.page])
        else:
            self.menu_selected=min(self.page,len(PAGES)-2)
            self.page=13
            self.log('open_index')

    def go_back(self,snapshot):
        if self.photo_preview:
            self.photo_preview=False;self.log('gallery_close');return
        if self.file_details:self.file_details=None;self.log('file_details_close');return
        if self.page==2 and self.folder:
            self.folder='/'.join(self.folder.split('/')[:-1]);self.selected=0
            self.log('sd_parent_folder',folder=self.folder);return
        self.page=0;self.log('home')

    def preview_image(self,photos):
        if self.page==3 and self.photo_preview and photos:
            return photos[self.gallery_selected]
        return None

    def input(self,s,snapshot,photos,now):
        back_now=(s['special']==4)
        if back_now and not self.last_back:self.go_back(snapshot)
        self.last_back=back_now
        if s['pressed']:
            x,y=s['x'],s['y']
            if self.page==1 and 70<=y<205 and not self.file_details:
                amount=max(0,min(100,round((x-18)/206*100)))
                if amount!=self.dim:self.dim=amount;self.log('software_dim_change',percent=amount)
            if not self.last_touch:
                if y<59 and not self.photo_preview:
                    self.page=(self.page+1)%len(PAGES)
                    self.file_details=None
                    self.log('page',name=PAGES[self.page])
                elif y>=248:
                    if x<80:self.do_prev(snapshot,photos)
                    elif x<160:self.do_next(snapshot,photos)
                    else:self.do_right(snapshot,photos)
                elif self.page==2 and not self.file_details and 65<=y<245:
                    offset=max(0,self.selected-1)
                    row=min(2,max(0,(y-65)//59))
                    target=offset+row
                    if target<len(self.entries(snapshot)):
                        self.selected=target;self.log('sd_select_touch',index=target)
                elif self.page==13 and 65<=y<245:
                    offset=max(0,min(len(PAGES)-5,self.menu_selected-1))
                    row=min(2,max(0,(y-65)//59))
                    target=offset+row
                    if target<len(PAGES)-1:
                        self.menu_selected=target
                        self.log('index_touch_select',page=PAGES[target])
                elif self.page==3 and not self.photo_preview and 65<=y<245:
                    offset=max(0,self.gallery_selected-1)
                    row=min(2,max(0,(y-65)//59))
                    target=offset+row
                    if target<len(photos):
                        self.gallery_selected=target;self.log('gallery_select_touch',index=target)
        self.last_touch=s['pressed']
        key=s['key_code'] if s['signed_key'] in (-1,1) and s['key_code'] in (34,35) else 0
        if key and (key!=self.key_edge or now-self.last_key_ts>.35):
            if key==35:self.do_prev(snapshot,photos)
            else:self.do_next(snapshot,photos)
            self.last_key_ts=now
        self.key_edge=key

    def lines(self,s,snapshot,photos):
        raw=self._raw_lines(s,snapshot,photos)
        if len(raw)!=5:raise AssertionError("Renderer needs exactly five lines")
        return [str(item)[:11] for item in raw]

    def _raw_lines(self,s,snapshot,photos):
        """Text layout with safe truncation in the public wrapper."""
        if self.file_details:
            e=self.file_details
            return ['FILE DETAILS',e['name'][:11],f'BYTES {e["bytes"]}'[:11],'READ ONLY','<    >   BK']
        if self.page==0:
            return ['HARDWARE LAB',f'BAT RAW {s["battery_cached_bucket"]}',
                    f'LCD RAW {s["lcd_cached_gpio"]}'[:11],f'SD FILES {snapshot["entries_total"]}'[:11],
                    '<    >  MENU']
        if self.page==1:
            return ['SOFT DISPLAY',f'LEVEL {self.dim:3d}',
                    'PIXELS ONLY','NO PWM API','-    +  MENU']
        if self.page==2:
            ents=self.entries(snapshot)
            start=max(0,self.selected-1)
            rows=[]
            for idx in range(start,start+3):
                if idx>=len(ents):rows.append('')
                else:
                    e=ents[idx];prefix='>' if idx==self.selected else ' '
                    prefix+='D' if e['directory'] else 'F'
                    rows.append((prefix+e['name'])[:11])
            return [('SD /'+self.folder.split('/')[-1] if self.folder else 'SD SNAPSHOT')[:11],
                    *rows,'<    >   OK']
        if self.page==3:
            start=max(0,self.gallery_selected-1)
            rows=[]
            for idx in range(start,start+3):
                if idx>=len(photos):rows.append('' if photos else 'NO PHOTOS')
                else:
                    prefix='>' if idx==self.gallery_selected else ' '
                    rows.append((prefix+photos[idx]['name'])[:11])
            return [f'GALLERY {len(photos)}'[:11],*rows,'<    >  VIEW']
        if self.page==4:
            return ['CAMERA', 'CAPTURE TBD', 'SENSOR API?', 'USB NO VIDEO', '>   GALLERY']
        if self.page==5:
            return ['INPUT LIVE',f'X{s["x"]:03} Y{s["y"]:03}'[:11],
                    f'KEY {s["key_code"]:03} {s["signed_key"]:+d}'[:11],
                    f'BACK {int(s["special"]==4)}','<    >  MENU']
        if self.page==6:
            return ['BATTERY', f'RAW {s["battery_cached_bucket"]}',
                    'NOT PERCENT','CHARGE TBD','<    >  MENU']
        if self.page==7:
            first=self.system.get('sd_driver_first_word_u32')
            return ['SD DRIVER',f'RAW {first:08X}'[:11] if first is not None else 'RAW N A',
                    f'HOST {snapshot["entries_total"]}'[:11], 'NATIVE TBD','<    >  MENU']
        if self.page==8:
            return ['AUDIO', 'SPEAKER TBD', 'MIC TBD','NO PCM API','<    >  MENU']
        if self.page==9:
            return ['LIGHTS',f'LCD RAW {s["lcd_cached_gpio"]}'[:11],
                    'LED API TBD','PWM API TBD','<    >  MENU']
        if self.page==10:
            return ['MEMORY', 'SCR 792 BYTE', 'HEAP UNTEST',
                    'RAM SIZE TBD','<    >  MENU']
        if self.page==11:
            return ['TIMERS', f'HOST {int(self.elapsed_s)} SEC'[:11],
                    f'FRAMES {self.frame_count}'[:11], 'RTC UNTEST','<    >  MENU']
        if self.page==12:
            return ['POWER', 'SLEEP TBD','WAKE TBD','NO POWER IO','<    >  MENU']
        if self.page==13:
            start=max(0,min(len(PAGES)-5,self.menu_selected-1))
            rows=[]
            for i in range(start,start+3):
                rows.append(('>'+PAGES[i] if i==self.menu_selected else ' '+PAGES[i])[:11])
            return ['TEST INDEX',*rows,'<    >  OPEN']
        raise AssertionError(self.page)


def safe_stock():
    fw=STOCK.read_bytes()
    if len(fw)!=STOCK_BYTES or hashlib.sha256(fw).hexdigest()!=STOCK_HASH:
        raise RuntimeError('Original stock firmware hash mismatch: refusing RAM writes')
    if fw[SCRATCH_OFFSET:SCRATCH_OFFSET+PAYLOAD_SIZE]!=bytes(PAYLOAD_SIZE):
        raise RuntimeError('Original stock scratch not all zero: refusing RAM writes')
    return fw


def evict(cam):
    for off in range(0,16384,MAX_CHUNK):cam.read(memory_read_cdb(0x02001000+off),MAX_CHUNK)


def live(duration,interval,sd_volume):
    fw=safe_stock()
    blob,meta=make_payload()
    snapshot=scan_volume(sd_volume)
    photos=load_photo_previews(snapshot,sd_volume)
    print(f'SD read-only HOST snapshot: {snapshot["entries_total"]} entries from {snapshot["source"]}',flush=True)
    print('NOTE: This is NOT native SD mounting or live firmware directory enumeration.',flush=True)
    print('DIM adjusts rendered text luminance, NOT the actual backlight.',flush=True)
    print(f'GALLERY: {len(photos)} real SD photos pre-decoded to monochrome previews. Capture NOT implemented.',flush=True)
    dev=choose_device(None,None);require_profile(dev)
    cam=TrialCam(dev,4,0x81,0x01,detach=True)
    state=State()
    report={'version':'denver-hardware-lab-0.1','utc':datetime.now(timezone.utc).isoformat(),
            'firmware_sha256':STOCK_HASH,'payload':meta,
            'sd_snapshot':snapshot,'native_sd_mounted_or_read':False,
            'physical_pwm_controlled':False,'camera_capture_supported':False,
            'gallery_photo_count':len(photos),
            'gallery_mode':'read-only Mac SD volume snapshot',
            'hardware_actions_enabled':HARDWARE_ACTIONS.copy(),
            'hardware_status_note':'Unverified peripherals have status pages only. No native calls.',
            'gallery_files':[{'name':p['name'],'relative_path':p['relative_path'],'bytes':p['bytes']} for p in photos],
            'flash_writes':False,'sd_writes':False,
            'samples':[],'status':'STARTED','duration_requested_s':duration,
            'capability_manifest':'capabilities.json'}
    RESULTS.mkdir(exist_ok=True)
    written=False
    last_data=None
    last_mode='text'
    last_photo=None
    report['last_step']='initializing'
    report['last_frame']=0
    try:
        report['last_step']='verify_runtime'
        verify_runtime(cam,fw)
        print('PASS: stock USB helpers and 792-byte zero scratch verified.',flush=True)
        report['last_step']='initial_payload_upload'
        for off in range(0,len(blob),MAX_CHUNK):
            cam.write_ram(SCRATCH_ADDR+off,blob[off:off+MAX_CHUNK]);written=True
        if read_mem(cam,SCRATCH_ADDR,len(blob))!=blob:raise RuntimeError('Payload readback mismatch; callback not invoked')
        evict(cam)
        print('LIVE TOUCH UI v1.2:',duration,'seconds. Tap and RELEASE the header to change pages.',flush=True)
        print('Payload reads touch directly; host updates text only after your finger is released.',flush=True)
        print('Bottom: left PREV / dim-, middle NEXT / dim+, right PAGE / OPEN.',flush=True)
        print('On SD: touch rows to select, right OK enters folders or shows file info.',flush=True)
        print('On GALLERY: select photos, right VIEW opens a real SD image; bottom left/right move photos.',flush=True)
        print('CAMERA page: capture is NOT enabled (native camera ABI unverified).',flush=True)
        print('On DISPLAY: slide finger horizontally across middle to change software dim.',flush=True)
        print('Physical UP/DOWN work too; Back returns to SD parent or home.',flush=True)
        start=time.monotonic()
        last_system_poll=-999.0
        count=0
        while time.monotonic()-start<duration:
            t=time.monotonic()-start
            report['last_step']='read_inputs'
            ss=sample(cam)
            state.elapsed_s=t
            state.frame_count=count
            if t-last_system_poll>=3.0:
                report['last_step']='read_system_snapshot'
                state.system=passive_system_snapshot(cam)
                last_system_poll=t
                report['system_snapshot_last']=state.system
            report['last_step']='process_input'
            state.input(ss,snapshot,photos,t)
            lines=state.lines(ss,snapshot,photos)
            active_photo=state.preview_image(photos)
            expected_mode='photo' if active_photo else 'text'
            expected_photo=active_photo['relative_path'] if active_photo else None
            textdata=make_text_data(lines,brightness=state.dim)
            # Never send RAM modifications while the finger is held or Back is active.
            if not ss['pressed'] and ss['special']!=4:
                if expected_mode!=last_mode or (expected_mode=='photo' and expected_photo!=last_photo):
                    if expected_mode=='photo':
                        new_blob, new_meta = make_gallery_payload(active_photo['bits'])
                    else:
                        new_blob=bytearray(blob)
                        new_blob[meta['text_offset']:meta['text_offset']+len(textdata)]=textdata
                        new_blob=bytes(new_blob)
                        new_meta=meta
                    report['last_step']='switch_renderer'
                    for offset in range(0,PAYLOAD_SIZE,MAX_CHUNK):
                        cam.write_ram(SCRATCH_ADDR+offset,new_blob[offset:offset+MAX_CHUNK])
                    if read_mem(cam,SCRATCH_ADDR,PAYLOAD_SIZE)!=new_blob:
                        raise RuntimeError('Renderer switch failed readback')
                    evict(cam)
                    last_mode=expected_mode
                    last_photo=expected_photo
                    last_data=textdata if expected_mode=='text' else None
                    report['last_step']='renderer_switch_verified'
                    print(f'RENDERER SWITCH: {last_mode} {last_photo or ""}',flush=True)
                elif expected_mode=='text' and last_data!=textdata:
                    report['last_step']='update_page_bitmap'
                    offset=meta['text_offset']
                    cam.write_ram(SCRATCH_ADDR+offset,textdata)
                    if read_mem(cam,SCRATCH_ADDR+offset,len(textdata))!=textdata:
                        raise RuntimeError('Text bitmap readback mismatch')
                    evict(cam)
                    last_data=textdata
                    report['last_step']='page_verified'
            expected_magic=GALLERY_MAGIC if last_mode=='photo' else MAGIC
            report['last_step']='execute_renderer'
            reply=cam.invoke()
            report['last_step']='read_renderer_result'
            marker_ptr=read_mem(cam,SCRATCH_ADDR+RESULT_OFF,8)
            marker,fb=struct.unpack('<II',marker_ptr)
            if marker.to_bytes(4,'little')!=expected_magic or not fb:
                raise RuntimeError(f'Draw callback returned unexpected marker/pointer: {marker_ptr.hex()}')
            count+=1
            report['last_frame']=count
            report['last_step']='frame_completed'
            if count<=5 or count%10==0:
                print(f'frame={count:03} page={PAGES[state.page]} '
                      f'touch=({ss["x"]},{ss["y"]}) pressed={int(ss["pressed"])} '
                      f'bat_raw={ss["battery_cached_bucket"]} lcd_raw={ss["lcd_cached_gpio"]} '
                      f'soft_dim={state.dim} mode={last_mode} data_updated={last_data==textdata}',flush=True)
            if count%10==0:
                report['samples'].append({'elapsed_s':round(t,3),'page':PAGES[state.page],
                                          'touch':ss,'soft_dim':state.dim,'renderer':last_mode,
                                          'photo':last_photo,'screen_lines':lines})
            time.sleep(interval)
        report['status']='COMPLETE'
    except KeyboardInterrupt:
        report['status']='USER_STOPPED';print('Stopped via Ctrl+C.',flush=True)
    except Exception as e:
        report['status']='ERROR';report['error']=f'{type(e).__name__}: {e}'
        print('STOPPED:',report['error'],file=sys.stderr,flush=True)
    finally:
        report['ui_events']=state.events
        report['frames']=count if 'count' in locals() else 0
        report['last_page']=PAGES[state.page]
        report['last_system_snapshot']=state.system
        report['last_photo_preview']=last_photo
        report['last_software_dim_percent']=state.dim
        if written:
            try:
                for off in range(0,PAYLOAD_SIZE,MAX_CHUNK):
                    cam.write_ram(SCRATCH_ADDR+off,bytes(min(MAX_CHUNK,PAYLOAD_SIZE-off)))
                report['scratch_restored']=read_mem(cam,SCRATCH_ADDR,PAYLOAD_SIZE)==bytes(PAYLOAD_SIZE)
                print('RAM scratch cleanup:', 'VERIFIED' if report['scratch_restored'] else 'FAILED',flush=True)
            except Exception as e:
                report['scratch_restore_error']=f'{type(e).__name__}: {e}'
                print('USB gone, cannot verify cleanup; power-cycle camera.',file=sys.stderr,flush=True)
        try:cam.close()
        except Exception as e:report['driver_warning']=str(e)
        name=datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ')
        path=RESULTS/f'touch-dashboard-{name}.json'
        path.write_text(json.dumps(report,indent=2)+'\n')
        print('REPORT:',path,flush=True)
        print('A frozen final display image may remain; USB reconnect/power cycle restores stock UI.',flush=True)
    return 0 if report['status'] in ('COMPLETE','USER_STOPPED') else 1


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--offline',action='store_true')
    p.add_argument('--run',action='store_true')
    p.add_argument('--detach',action='store_true')
    p.add_argument('--seconds',type=int,default=90)
    p.add_argument('--interval',type=float,default=.14)
    p.add_argument('--sd-volume',type=Path)
    args=p.parse_args()
    if args.offline:
        print(json.dumps(make_payload()[1],indent=2));return 0
    if not args.run or not args.detach:raise SystemExit('Live mode requires --run --detach; no USB command sent')
    if sys.platform!='darwin':raise SystemExit('Live USB mode supported only in macOS launcher')
    if not 10<=args.seconds<=300 or not .04<=args.interval<=1:
        raise SystemExit('Duration 10..300 seconds and frame interval .04..1 required')
    return live(args.seconds,args.interval,args.sd_volume)

if __name__=='__main__':raise SystemExit(main())

#!/usr/bin/env python3
"""Send a host-rendered Lyra screen to the Denver's stock USB graphics path."""
from __future__ import annotations

import argparse
from contextlib import redirect_stderr
import ctypes
from datetime import datetime, timezone
import hashlib
import io
import json
from pathlib import Path
import struct
import sys
import time

ROOT = Path(__file__).resolve().parent
LAB = ROOT.parent / 'denver_hardware_lab_04_3'
sys.path.insert(0, str(ROOT))
sys.path.insert(1, str(LAB))

from denver_ram_hello_trial import MAX_CHUNK, PAYLOAD_SIZE, SCRATCH_ADDR, TrialCam, read_mem, verify_runtime
from denver_usb_ram_readonly_probe import FLASH_BIAS, RAM_BASE, STOCK_HASH, choose_device
from hardware_lab import clear, evict, stock_verified
from payload import TOUCH
from system_usb_probe import require_profile, verify_live_apis, validate_sd_filename

import bitmap
from buttons import Buttons
import emulator_bridge
import full_screen

SOURCE_W, SOURCE_H = 320, 240
IMAGE_H = bitmap.WIDTH * SOURCE_H // SOURCE_W
IMAGE_TOP = (bitmap.HEIGHT - IMAGE_H) // 2


class Journal:
    def __init__(self, file):
        self.file = file
        self.started = time.monotonic()
        self.stage = 'start'

    def record(self, event, **data):
        entry = {'seconds': round(time.monotonic() - self.started, 3), 'event': event, **data}
        print(json.dumps(entry), file=self.file, flush=True)

    def begin(self, stage):
        self.stage = stage
        self.record('stage', stage=stage)


def calibration_image():
    from PIL import Image, ImageDraw

    im = Image.new('P', (bitmap.WIDTH, bitmap.HEIGHT))
    draw = ImageDraw.Draw(im)
    draw.rectangle((0, 0, bitmap.WIDTH - 1, bitmap.HEIGHT - 1), outline=1)
    draw.rectangle((2, 2, 16, 11), fill=2)
    draw.rectangle((27, 2, 41, 11), fill=3)
    draw.polygon([(22, 13), (32, 23), (25, 23), (25, 31), (19, 31), (19, 23), (12, 23)], fill=1)
    draw.rectangle((3, 27, 6, 32), fill=1)
    return list(im.tobytes())


def lyra_images():
    from PIL import Image

    lib = ctypes.CDLL(str(LAB / 'liblyra_gui.dylib'))
    lib.lyra_gui_init.argtypes = []
    lib.lyra_gui_init.restype = ctypes.c_bool
    lib.lyra_gui_update_playback.argtypes = [ctypes.c_bool, ctypes.c_int32, ctypes.c_int32]
    lib.lyra_gui_update_playback.restype = None
    lib.lyra_gui_tick.argtypes = [ctypes.c_uint32]
    lib.lyra_gui_tick.restype = None
    lib.lyra_gui_get_frame_rgb565.argtypes = [ctypes.POINTER(ctypes.c_uint16)]
    lib.lyra_gui_get_frame_rgb565.restype = None
    if not lib.lyra_gui_init():
        raise RuntimeError('The local Lyra LVGL bridge could not initialize')

    frames = {}
    buf = (ctypes.c_uint16 * (SOURCE_W * SOURCE_H))()
    for name, playing in (('paused', False), ('playing', True)):
        lib.lyra_gui_update_playback(playing, 45000, 215000)
        lib.lyra_gui_tick(40)
        lib.lyra_gui_get_frame_rgb565(buf)
        rgb = bytes(component for p in buf for component in
                    (((p >> 11) & 31) * 255 // 31, ((p >> 5) & 63) * 255 // 63, (p & 31) * 255 // 31))
        im = Image.frombytes('RGB', (SOURCE_W, SOURCE_H), rgb)
        im = im.resize((bitmap.WIDTH, IMAGE_H), Image.Resampling.BOX)
        pixels = [2 if b > 95 and g > 85 and r * 2 < b else 1 if max(r, g, b) > 76 else 0
                  for r, g, b in struct.iter_unpack('BBB', im.tobytes())]
        frames[name] = ([0] * (IMAGE_TOP * bitmap.WIDTH) + pixels
                        + [0] * ((bitmap.HEIGHT - IMAGE_TOP - IMAGE_H) * bitmap.WIDTH))
        # The bridge's original glyph reduces to a dot at 44 pixels wide.
        # Redraw just that glyph inside the existing control's visible area.
        glyph = ('11011',) * 5 if playing else ('10000', '11100', '11111', '11100', '10000')
        for row, line in enumerate(glyph, 27):
            for col, ink in enumerate(line, 20):
                frames[name][row * bitmap.WIDTH + col] = 0 if ink == '1' else 2
    if frames['paused'] == frames['playing']:
        raise RuntimeError('The play/pause icon did not survive bitmap conversion')
    return frames


def save_preview(pixels, path):
    from PIL import Image

    im = Image.new('P', (bitmap.WIDTH, bitmap.HEIGHT))
    im.putpalette([v for color in bitmap.PALETTE for v in color])
    im.putdata(pixels)
    panel = Image.new('RGB', (240, 320))
    panel.paste(im.convert('RGB').resize((bitmap.WIDTH * bitmap.SCALE, bitmap.HEIGHT * bitmap.SCALE),
                                        Image.Resampling.NEAREST), (bitmap.LEFT, bitmap.TOP))
    panel.save(path)


def touch_state(cam):
    raw = read_mem(cam, TOUCH, 32)
    x, y = struct.unpack_from('<II', raw, 12)
    released, special = struct.unpack_from('<II', raw, 24)
    pressed = released == 0 and special in (1, 2) and x < 240 and y < 320
    return x, y, released, special, pressed


def play_hit(x, y):
    # Map Denver LCD coordinates to the existing LVGL bridge's play button.
    sx = (x - bitmap.LEFT) * SOURCE_W // (bitmap.SCALE * bitmap.WIDTH)
    sy = (y - bitmap.TOP - IMAGE_TOP * bitmap.SCALE) * SOURCE_H // (bitmap.SCALE * IMAGE_H)
    return 120 <= sx < 200 and 186 <= sy < 228


def checked_write(cam, offset, data, journal):
    start = time.monotonic()
    for i in range(0, len(data), MAX_CHUNK):
        cam.write_ram(SCRATCH_ADDR + offset + i, data[i:i + MAX_CHUNK])
    actual = read_mem(cam, SCRATCH_ADDR + offset, len(data))
    expected_hash = hashlib.sha256(data).hexdigest()
    journal.record('ram_transfer', offset=offset, bytes=len(data), expected_sha256=expected_hash,
                   readback_sha256=hashlib.sha256(actual).hexdigest(), matched=actual == data,
                   duration_ms=round((time.monotonic() - start) * 1000, 1))
    if actual != data:
        raise RuntimeError('RAM readback differs from the uploaded bytes')
    evict(cam)


class HardwareAudioStreamer:
    def __init__(self, cam, journal, volume, duration, mp3_entries=None, card_paths=None):
        import sd_audio
        from stock_mp3 import QUEUE_DEPTH, StockMP3

        self.sd_audio = sd_audio
        self.cam = cam
        self.journal = journal
        self.volume = volume
        self.max_bytes = min(sd_audio.MAX_PCM_BYTES, int(duration * sd_audio.RATE * 2))
        entries = {'mp3_pump': SCRATCH_ADDR + full_screen.MP3_PUMP_OFFSET, **mp3_entries} if mp3_entries else None
        self.native = sd_audio.Native(cam, journal, full_screen.NATIVE_ARGS, entries)
        self.mp3 = StockMP3(self.native) if mp3_entries else None
        self.mp3_queue_address = QUEUE_DEPTH
        self.card_paths = card_paths or {}
        self.pcm_addr = None
        self.slot = None
        self.saved_audio = None
        self.ends_at = None
        self.active_mp3_track = None
        self.next_mp3_service = 0.0
        self.next_mp3_report = 0.0
        self.mp3_min_queue = None

    def stop(self):
        native = self.native
        if native.pending:
            raise RuntimeError('The Denver audio callback did not confirm its return')
        if self.mp3:
            self.mp3.stop()
            self.active_mp3_track = None
        if self.saved_audio is not None:
            callback, volume = self.saved_audio
            native.expect(0, 'audio_play_stop')
            native.expect(0, 'audio_set_cb', callback)
            native.expect(0, 'audio_set_vol', volume)
            native.expect(0, 'audio_play_stop')
            self.saved_audio = None
        if self.slot is not None:
            native.expect(0, 'sd_close', self.slot)
            self.slot = None
        if self.pcm_addr is not None:
            native.call('heap_free', self.pcm_addr)
            self.pcm_addr = None
        self.ends_at = None

    def set_volume(self, volume):
        volume = max(0, min(90, volume))
        if volume == self.volume:
            return None
        self.volume = volume
        if self.ends_at is not None or (self.mp3 and self.mp3.started):
            self.native.expect(0, 'audio_set_vol', self.volume)
            actual = read_mem(self.cam, self.sd_audio.VOLUME_ADDR, 1)[0]
            if actual != self.volume:
                raise RuntimeError(f'Denver gain readback {actual} differs from requested {self.volume}')
            return actual
        return None

    def service(self, now):
        if self.active_mp3_track is not None and now >= self.next_mp3_service:
            depth = struct.unpack('<H', read_mem(self.cam, self.mp3_queue_address, 2))[0]
            self.mp3_min_queue = depth if self.mp3_min_queue is None else min(depth, self.mp3_min_queue)
            if now >= self.next_mp3_report:
                self.journal.record('audio_mp3_queue', depth=depth, minimum=self.mp3_min_queue)
                self.next_mp3_report = now + 1
                self.mp3_min_queue = None
            if not self.mp3.service():
                self.stop()
                self.journal.record('audio_mp3_finished')
            self.next_mp3_service = time.monotonic() + .003
        if self.ends_at is not None and now >= self.ends_at:
            self.stop()
            self.journal.record('audio_preview_finished')

    def save_audio(self):
        audio = self.sd_audio
        callback = struct.unpack('<I', read_mem(self.cam, audio.CALLBACK_ADDR, 4))[0]
        volume = read_mem(self.cam, audio.VOLUME_ADDR, 1)[0]
        if volume > 90:
            raise RuntimeError('Stock volume is outside its known range')
        self.saved_audio = callback, volume

    def play_track(self, track):
        if self.active_mp3_track == track:
            self.journal.record('audio_mp3_duplicate_ignored', selected_track=track)
            return
        self.stop()
        suffix = Path(track).suffix.casefold()
        if suffix != '.wav' and (suffix != '.mp3' or self.mp3 is None):
            raise ValueError('Expected a 16 kHz mono PCM WAV or an MP3 with --native-mp3 enabled')
        audio = self.sd_audio
        native = self.native
        native.expect(0, 'audio_status')
        card_path = self.card_paths.get(track.casefold(), track)
        filename = validate_sd_filename(card_path)
        result = native.call('sd_open', native.data_addr, 1, extra=filename)
        if not 0 <= result <= 3:
            raise ValueError(f'Could not open {track} on the physical Denver SD card')
        self.slot = slot = result
        if suffix == '.mp3':
            self.mp3.initialize(slot)
            self.save_audio()
            self.mp3.start(slot, self.volume)
            self.active_mp3_track = track
            self.next_mp3_service = 0.0
            self.next_mp3_report = 0.0
            self.mp3_min_queue = None
            self.journal.record('audio_mp3_started', selected_track=track, card_path=card_path,
                                source='physical Denver SD', decoder='stock Denver MP3')
            print(f'Denver MP3 decoder started {track} from {card_path}.', flush=True)
            return

        def read_at(offset, count):
            native.expect(offset, 'sd_lseek', slot, offset, 0)
            native.expect(count, 'sd_read', slot, native.data_addr, count)
            return read_mem(self.cam, native.data_addr, count)

        file_size = native.call('sd_size', slot)
        if file_size < 12:
            raise ValueError(f'Invalid WAV size for {track}')
        offset, length = audio.find_pcm(read_at, file_size, max_pcm_bytes=self.max_bytes)
        allocated = native.call('heap_alloc', length, 4)
        if not (audio.HEAP_START <= allocated <= audio.HEAP_END - length and allocated % 4 == 0):
            raise ValueError(f'Denver could not allocate a validated audio buffer ({allocated:#x})')
        self.pcm_addr = allocated
        native.expect(offset, 'sd_lseek', slot, offset, 0)
        for done in range(0, length, 4096):
            count = min(4096, length - done)
            native.expect(count, 'sd_read', slot, allocated + done, count)
        native.expect(0, 'sd_close', slot)
        self.slot = None
        self.journal.record('audio_pcm_ready', selected_track=track, card_path=card_path,
                            pcm_bytes=length, source='physical Denver SD')

        self.save_audio()
        native.expect(0, 'audio_set_cb', 0)
        native.expect(0, 'audio_set_vol', self.volume)
        native.expect(0, 'audio_play_start', audio.RATE, allocated, length)
        duration = length / (audio.RATE * 2)
        self.ends_at = time.monotonic() + duration + .2
        self.journal.record('audio_dac_started', selected_track=track, card_path=card_path,
                            duration_s=duration, volume=self.volume)
        print(f'Denver DAC started {track} ({duration:.2f}s, volume {self.volume}).', flush=True)


def indexed_audio_paths(index, music_dir):
    paths = {}
    for entry in json.loads(index.read_text())['tracks']:
        path = Path(entry['path'])
        if path.name.startswith('._') or str(path.parent).casefold() not in ('.', music_dir.casefold()):
            continue
        short_path = entry['short_path']
        validate_sd_filename(short_path)
        paths[str(path).casefold()] = short_path
        paths.setdefault(path.name.casefold(), short_path)
    return paths


def run_live(args, frames, journal, portrait=None, relay=None):
    cam = None
    scratch_dirty = False
    scratch_restored = None
    callback_pending = False
    audio_streamer = None
    current_audio_seq = 0
    current_lyra_volume = None
    next_volume_poll = 0.0
    status = 'error'
    draws = taps = samples = forwarded_touches = forwarded_buttons = 0
    displayed = 'none'
    full_frame = portrait is not None or relay is not None
    use_audio = args.denver_audio or args.audio_file is not None

    def sync_volume():
        nonlocal current_lyra_volume
        if audio_streamer is None or relay.audio_volume is None or relay.audio_volume == current_lyra_volume:
            return
        volume, limit = relay.audio_volume
        gain = (volume * 90 + 50) // 100
        actual = audio_streamer.set_volume(gain)
        current_lyra_volume = relay.audio_volume
        journal.record('lyra_volume_synced', lyra_volume=volume, lyra_limit=limit,
                       denver_gain=gain, hardware_readback=actual)

    def play_audio(track):
        try:
            audio_streamer.play_track(track)
        except ValueError as exc:
            audio_streamer.stop()
            journal.record('audio_track_skipped', selected_track=track, message=str(exc))
            print(f'Denver audio: {exc}', file=sys.stderr, flush=True)

    def invoke_display():
        nonlocal callback_pending
        callback_pending = True
        reply = cam.invoke()
        callback_pending = False
        marker, fb = struct.unpack('<4sI', read_mem(cam, SCRATCH_ADDR + bitmap.RESULT, 8))
        if marker != bitmap.MARKER or fb not in bitmap.BUFFERS:
            raise RuntimeError(f'Graphics callback returned marker {marker.hex()} and framebuffer {fb:#010x}')
        return reply.hex(), fb

    def draw(name, data=None):
        nonlocal draws
        if full_frame:
            journal.begin(f'acquire-framebuffer-{name}')
            checked_write(cam, full_screen.CONTROL, bytes(16), journal)
            _, address = invoke_display()
            journal.record('framebuffer_acquired', address=hex(address), name=name)
            service_audio = None
            if audio_streamer and audio_streamer.active_mp3_track is not None:
                service_audio = lambda: audio_streamer.service(time.monotonic())
            cam.upload_frame(address, frames[name], journal, service_audio)
            journal.begin(f'present-{name}')
            checked_write(cam, full_screen.CONTROL, struct.pack('<II8x', 1, address), journal)
            reply, fb = invoke_display()
            if fb != address:
                raise RuntimeError('The submitted framebuffer changed')
        else:
            if data is not None:
                journal.begin(f'upload-frame-data-{name}')
                checked_write(cam, len(initial_code), data, journal)
                journal.begin(f'present-{name}')
            reply, fb = invoke_display()
        draws += 1
        return reply, hex(fb)

    try:
        journal.begin('verify-stock-file')
        stock = stock_verified()
        journal.record('stock_file_verified', sha256=STOCK_HASH)
        if use_audio:
            from sd_stream import claim_sd_device

            cam = claim_sd_device(journal, camera=full_screen.FrameCam)
        else:
            journal.begin('find-denver-usb-device')
            dev = choose_device(None, None)
            require_profile(dev)
            journal.record('usb_profile', vid_pid=f'{dev.idVendor:04x}:{dev.idProduct:04x}',
                           interface=4, endpoint_in='0x81', endpoint_out='0x01')
            journal.begin('claim-usb-interface')
            camera = full_screen.FrameCam if full_frame else TrialCam
            cam = camera(dev, 4, 0x81, 0x01, detach=True)
        journal.begin('verify-live-firmware-and-scratch')
        verify_runtime(cam, stock)
        journal.record('live_verified', scratch_address=hex(SCRATCH_ADDR), scratch_bytes=PAYLOAD_SIZE)
        journal.begin('verify-live-display-routines')
        for address in (bitmap.ALLOC, bitmap.FILL, bitmap.PRESENT):
            offset = address - RAM_BASE + FLASH_BIAS
            actual = read_mem(cam, address, 32)
            matched = actual == stock[offset:offset + len(actual)]
            journal.record('display_routine', address=hex(address), matched=matched,
                           sha256=hashlib.sha256(actual).hexdigest())
            if not matched:
                raise RuntimeError(f'Live display routine at {address:#010x} differs from stock')

        if use_audio:
            from sd_audio import CALLS
            from stock_mp3 import ENTRIES

            verify_live_apis(cam, stock, CALLS)
            mp3_entries = ENTRIES if args.native_mp3 else None
            if mp3_entries:
                for name, address in mp3_entries.items():
                    offset = address - RAM_BASE + FLASH_BIAS
                    if read_mem(cam, address, 24) != stock[offset:offset + 24]:
                        raise RuntimeError(f'Stock {name} fingerprint differs on the device')
            audio_streamer = HardwareAudioStreamer(cam, journal, args.audio_volume, args.audio_duration,
                                                   mp3_entries, args.card_paths)

        journal.begin('upload-display-code')
        scratch_dirty = True  # Include partial writes in cleanup.
        if full_frame:
            checked_write(cam, 0, full_screen.build_code(native_audio=use_audio, native_mp3=args.native_mp3), journal)
            first = next(iter(frames))
            reply, fb = draw(first)
            displayed = first
            if relay:
                print('Lyra emulator is on the Denver. Try opening Library and returning to Now Playing.', flush=True)
            else:
                print('Tap the cyan Play button at the bottom of the full-screen Lyra UI.', flush=True)
        else:
            initial_code, initial_data = frames['calibration']
            checked_write(cam, 0, initial_code + initial_data, journal)
            displayed = 'calibration'
            journal.begin('present-calibration')
            reply, fb = draw(displayed)
            print('Check the Denver for a cyan block on the left, orange on the right, and a white up arrow.', flush=True)
        journal.record('frame', name=displayed, framebuffer=fb, callback_hex=reply, fresh_marker=True)

        if args.audio_file:
            play_audio(args.audio_file)

        started = time.monotonic()
        until = started + args.seconds
        calibration_until = started + 5
        next_refresh = started + .25
        last_touch = None
        armed = False
        state = 'paused'
        hit = portrait.play_hit if portrait else play_hit
        buttons = Buttons() if relay and relay.buttons_enabled else None
        while time.monotonic() < until:
            now = time.monotonic()
            if audio_streamer:
                audio_streamer.service(now)
            journal.stage = 'read-touch'
            touch = touch_state(cam)
            samples += 1
            x, y, released, special, pressed = touch
            wanted = displayed
            if touch != last_touch:
                journal.record('touch', x=x, y=y, released=released, special=special, pressed=pressed)
            if special == 4 and not buttons:
                status = 'back'
                break
            if relay:
                forwarded = relay.touch(x, y, pressed)
                if forwarded is not None:
                    forwarded_touches += 1
                    journal.record('emulator_touch', **forwarded)
                if buttons:
                    journal.stage = 'read-buttons'
                    action = buttons.sample(cam, special, now, journal)
                    if action:
                        relay.button(action)
                        forwarded_buttons += 1
                        journal.record('emulator_button', action=action)
                        print(f'Denver button: {action}', flush=True)
                if pressed and audio_streamer and now >= next_volume_poll:
                    relay.frame(metadata_only=True)
                    sync_volume()
                    next_volume_poll = time.monotonic() + .1
                if not pressed and now >= next_refresh:
                    journal.stage = 'poll-emulator-frame'
                    panel = relay.frame()
                    sync_volume()
                    if args.denver_audio and relay.audio_seq != current_audio_seq:
                        current_audio_seq = relay.audio_seq
                        journal.record('lyra_audio_selection', track=relay.audio_track,
                                       playing=relay.audio_playing, sequence=current_audio_seq)
                        if relay.audio_playing and relay.audio_track:
                            play_audio(relay.audio_track)
                        else:
                            audio_streamer.stop()
                    if panel is not None:
                        wanted = f'emulator-{relay.sequence}'
                        frames.clear()
                        frames[wanted] = full_screen.to_frame(panel, args.swap_uv)
                        reply, fb = draw(wanted)
                        journal.record('frame', name=wanted, framebuffer=fb, callback_hex=reply, fresh_marker=True)
                        displayed = wanted
                        next_refresh = time.monotonic() + .12
                time.sleep(.002 if audio_streamer and audio_streamer.active_mp3_track is not None else .04)
                continue
            if displayed == 'calibration' and now >= calibration_until and not pressed:
                wanted = state
            elif displayed != 'calibration':
                if pressed:
                    if not last_touch or not last_touch[-1]:
                        armed = hit(x, y)
                    elif not hit(x, y):
                        armed = False
                elif last_touch and last_touch[-1]:
                    if armed and released != 0:
                        state = 'playing' if state == 'paused' else 'paused'
                        wanted = state
                        taps += 1
                        journal.record('play_button', state=state, last_pressed_xy=list(last_touch[:2]))
                        print(f'Touch received. Lyra screen state is now {state.upper()}.', flush=True)
                    armed = False
            last_touch = touch
            if wanted != displayed:
                if portrait:
                    reply, fb = draw(wanted)
                else:
                    code, frame = frames[wanted]
                    if code != initial_code:
                        raise RuntimeError('Renderer code changed between frames')
                    reply, fb = draw(wanted, frame)
                journal.record('frame', name=wanted, framebuffer=fb, callback_hex=reply, fresh_marker=True)
                if displayed == 'calibration':
                    print('Tap the cyan Play button near the bottom center of the Lyra image.', flush=True)
                displayed = wanted
                next_refresh = time.monotonic() + .25
            elif not portrait and not pressed and now >= next_refresh:
                journal.stage = f'refresh-{displayed}'
                draw(displayed)
                next_refresh = time.monotonic() + .25
            time.sleep(.05)
        else:
            status = 'complete'
    except KeyboardInterrupt:
        status = 'interrupted'
    except Exception as exc:
        journal.record('error', stage=journal.stage, type=type(exc).__name__, message=str(exc))
        print(f'Stopped during {journal.stage}. {type(exc).__name__}: {exc}', file=sys.stderr, flush=True)
    finally:
        if relay and relay.last_point is not None:
            try:
                relay.touch(0, 0, False)
            except Exception as exc:
                journal.record('emulator_release_error', message=str(exc))
        if cam is not None:
            if callback_pending or (audio_streamer and audio_streamer.native.pending):
                scratch_restored = False
                status = 'error'
                journal.record('cleanup_skipped', reason='callback return unconfirmed')
                print('The callback did not confirm its return. Power-cycle the Denver before retrying.',
                      file=sys.stderr)
            elif scratch_dirty:
                try:
                    if audio_streamer is not None:
                        audio_streamer.stop()
                    journal.begin('restore-scratch')
                    scratch_restored = clear(cam)
                    if not scratch_restored:
                        raise RuntimeError('Scratch RAM did not read back as all zeroes')
                except Exception as exc:
                    scratch_restored = False
                    status = 'error'
                    journal.record('cleanup_error', stage=journal.stage, message=str(exc))
                    print(f'Could not verify scratch cleanup. Power-cycle the Denver. {exc}', file=sys.stderr)
            try:
                journal.begin('release-usb-interface')
                warning = io.StringIO()
                with redirect_stderr(warning):
                    cam.close()
                message = warning.getvalue().strip()
                journal.record('usb_closed', warning=message or None)
                if message:
                    print(message, file=sys.stderr)
            except Exception as exc:
                status = 'error'
                journal.record('cleanup_error', stage=journal.stage, message=str(exc))
                print(f'USB release issue. Reconnect the Denver. {exc}', file=sys.stderr)
        journal.record('summary', status=status, draw_callbacks=draws, play_taps=taps,
                       touch_samples=samples, emulator_touch_events=forwarded_touches,
                       emulator_button_events=forwarded_buttons,
                       last_frame=displayed, scratch_restored=scratch_restored)
        touch_result = (f'Emulator touch events: {forwarded_touches} | Button events: {forwarded_buttons}'
                        if relay else f'Play taps: {taps}')
        print(f'{status.upper()} | Draw callbacks: {draws} | {touch_result} | Scratch restored: {scratch_restored}',
              flush=True)
    return int(status == 'error')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--usb', action='store_true', help='Run the RAM-only test on a connected Denver')
    parser.add_argument('--full-screen', action='store_true', help='Use the native-size 240×320 LVGL layout')
    parser.add_argument('--emulator', action='store_true', help='Stream the original Lyra firmware UI from the local relay')
    parser.add_argument('--buttons', action='store_true', help='Require the button-enabled Lyra emulator relay')
    parser.add_argument('--emulator-port', type=int, default=emulator_bridge.PORT, help='Local emulator relay port')
    parser.add_argument('--seconds', type=int, default=35, help='Session duration, 10–300 seconds (default 35)')
    parser.add_argument('--swap-uv', action='store_true', help='Swap chroma channels if the color test is reversed')
    parser.add_argument('--denver-audio', action='store_true',
                        help='Route the track selected in Lyra to the Denver audio hardware')
    parser.add_argument('--native-mp3', action='store_true',
                        help='Enable the Denver stock MP3 decoder during the USB session')
    parser.add_argument('--sd-index', type=Path, help='Use physical filenames from a Denver SD index JSON')
    parser.add_argument('--sd-music-dir', default='AUDIO',
                        help='Physical directory for matching flattened Lyra track names (default AUDIO)')
    parser.add_argument('--audio-file', default=None,
                        help='Play one named PCM WAV from the physical Denver SD while showing a full-screen frame')
    parser.add_argument('--audio-volume', type=int, default=24,
                        help='Denver gain before Lyra reports volume or for manual playback (0–90, default 24)')
    parser.add_argument('--audio-duration', type=float, default=1.5, help='Preview duration in seconds (0.3–1.5, default 1.5)')
    args = parser.parse_args()
    if not 10 <= args.seconds <= 300:
        parser.error('--seconds must be between 10 and 300')
    if not 1 <= args.emulator_port <= 65535:
        parser.error('--emulator-port must be between 1 and 65535')
    if args.emulator and args.full_screen:
        parser.error('--emulator already uses full-screen output')
    if args.buttons and not args.emulator:
        parser.error('--buttons requires --emulator')

    if args.denver_audio and (not args.usb or not args.emulator or args.audio_file):
        parser.error('--denver-audio requires --usb --emulator and cannot be combined with --audio-file')
    if args.audio_file and (not args.usb or not (args.emulator or args.full_screen)):
        parser.error('--audio-file requires --usb and either --full-screen or --emulator')
    if (args.native_mp3 or args.sd_index) and not (args.denver_audio or args.audio_file):
        parser.error('--native-mp3 and --sd-index require --denver-audio or --audio-file')
    if not 0 <= args.audio_volume <= 90 or not .3 <= args.audio_duration <= 1.5:
        parser.error('Use audio volume 0–90 and duration 0.3–1.5 seconds')
    try:
        args.card_paths = indexed_audio_paths(args.sd_index, args.sd_music_dir) if args.sd_index else {}
    except (OSError, TypeError, KeyError, ValueError) as exc:
        parser.error(f'Cannot read the Denver SD index: {exc}')

    results = ROOT / 'results'
    results.mkdir(exist_ok=True)
    stem = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    report = results / f'{stem}.jsonl'
    print(f'Run report: {report}', flush=True)
    with report.open('x', encoding='utf-8') as file:
        journal = Journal(file)
        journal.record('start', utc=stem, mode='usb' if args.usb else 'offline', swap_uv=args.swap_uv,
                       requested_duration_s=args.seconds, flash_writes=False, sd_writes=False,
                       panel=[240, 320], full_screen=args.full_screen or args.emulator, emulator=args.emulator,
                       native_mp3=args.native_mp3, sd_index=str(args.sd_index) if args.sd_index else None,
                       visual_confirmation='inspect the Denver screen')
        try:
            journal.begin('prepare-host-bitmaps')
            frames = {}
            portrait = full_screen.Portrait() if args.full_screen else None
            relay = emulator_bridge.Relay(args.emulator_port) if args.emulator else None
            if relay:
                journal.begin('get-first-emulator-frame')
                panel = relay.frame()
                journal.record('emulator_controls', buttons_enabled=relay.buttons_enabled, port=args.emulator_port)
                if args.buttons and not relay.buttons_enabled:
                    raise RuntimeError('The selected relay is running without Denver buttons. '
                                       'Start emulator_bridge.py --buttons and use its port here.')
                if panel is None:
                    raise RuntimeError('The relay has no frame yet. Wait for Lyra to boot in the browser.')
                name = f'emulator-{relay.sequence}'
                preview = results / f'{stem}-{name}.png'
                panel.save(preview)
                frames[name] = full_screen.to_frame(panel, args.swap_uv)
                journal.record('prepared_frame', name=name, preview=preview.name,
                               frame_bytes=len(frames[name]), sha256=hashlib.sha256(frames[name]).hexdigest())
            elif portrait:
                for name in ('paused', 'playing'):
                    image = portrait.image(name == 'playing')
                    preview = results / f'{stem}-{name}.png'
                    image.save(preview)
                    frames[name] = full_screen.to_frame(image, args.swap_uv)
                    journal.record('prepared_frame', name=name, preview=preview.name,
                                   frame_bytes=len(frames[name]), sha256=hashlib.sha256(frames[name]).hexdigest())
                if frames['paused'] == frames['playing']:
                    raise RuntimeError('The full-screen playback state did not change')
            else:
                for name, pixels in {'calibration': calibration_image(), **lyra_images()}.items():
                    code, data = bitmap.build(pixels, args.swap_uv)
                    frames[name] = (code, data)
                    preview = results / f'{stem}-{name}.png'
                    save_preview(pixels, preview)
                    journal.record('prepared_frame', name=name, preview=preview.name, code_bytes=len(code),
                                   frame_bytes=bitmap.PIXEL_BYTES, sha256=hashlib.sha256(code + data).hexdigest())
            if args.usb:
                return run_live(args, frames, journal, portrait, relay)
            journal.record('summary', status='offline_complete', usb_access=False)
            print(f'Prepared {", ".join(frames)} previews. Use --usb for the Denver.', flush=True)
            return 0
        except Exception as exc:
            journal.record('error', stage=journal.stage, type=type(exc).__name__, message=str(exc))
            journal.record('summary', status='error')
            print(f'Stopped during {journal.stage}. {type(exc).__name__}: {exc}', file=sys.stderr, flush=True)
            return 1


if __name__ == '__main__':
    sys.exit(main())

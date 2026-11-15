"""Loopback relay for Lyra's upstream browser emulator and the Denver USB test."""
import argparse
from collections import deque
from datetime import datetime, timezone
import errno
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import threading
from urllib.error import URLError
from urllib.parse import parse_qs, quote, unquote, urlsplit
from urllib.request import Request, urlopen
import webbrowser

ROOT = Path(__file__).resolve().parent
REPO = ROOT.parent
UPSTREAM = REPO / 'tools' / 'emulator'
FIRMWARE = ROOT / 'lyra_firmware_merged.bin'
PREVIOUS_BUTTON_FIRMWARE = ROOT / 'lyra_firmware_denver_buttons.bin'
BUTTON_FIRMWARE = ROOT / 'lyra_firmware_denver_volume.bin'
STORAGE = ROOT / '.emulator-storage'
BUTTON_STORAGE = ROOT / '.emulator-buttons-storage'
DENVER_SD_IMAGE = ROOT / 'denver-sd-snapshot.img'
PORT = 8765
SOURCE_W, SOURCE_H = 320, 480
PANEL_W, PANEL_H = 240, 320
FIT_W = round(SOURCE_W * PANEL_H / SOURCE_H)
LEFT = (PANEL_W - FIT_W) // 2
FRAME_HEADER = struct.pack('<BHH', 1, SOURCE_W, SOURCE_H)
FRAME_SIZE = len(FRAME_HEADER) + SOURCE_W * SOURCE_H * 2
HEADERS = {'X-Lyra-Bridge': '1'}
BUTTONS = ('volume-up', 'volume-down', 'back')


def fit_frame(frame):
    from PIL import Image

    if len(frame) != FRAME_SIZE or not frame.startswith(FRAME_HEADER):
        raise ValueError('Expected a full 320×480 RGB565 frame from Lyra')
    original = Image.frombytes('RGB', (SOURCE_W, SOURCE_H), frame[5:], 'raw', 'BGR;16')
    panel = Image.new('RGB', (PANEL_W, PANEL_H))
    panel.paste(original.resize((FIT_W, PANEL_H), Image.Resampling.LANCZOS), (LEFT, 0))
    return panel


class Relay:
    def __init__(self, port):
        self.url = f'http://127.0.0.1:{port}/denver'
        self.sequence = 0
        self.last_point = None
        self.buttons_enabled = False
        self.audio_track = None
        self.audio_seq = 0
        self.audio_playing = False
        self.audio_volume = None

    def _request(self, path, body=None):
        try:
            return urlopen(Request(self.url + path, data=body, headers=HEADERS), timeout=2)
        except URLError as error:
            raise RuntimeError(f'Lyra emulator relay unavailable at {self.url}: {error.reason}') from error

    def frame(self, metadata_only=False):
        with self._request(f'/frame?after={self.sequence}&metadata={int(metadata_only)}') as response:
            self.buttons_enabled = response.headers.get('X-Denver-Buttons') == '1'
            self.audio_track = unquote(response.headers.get('X-Denver-Audio-Track', '')) or None
            self.audio_seq = int(response.headers.get('X-Denver-Audio-Seq', '0'))
            self.audio_playing = response.headers.get('X-Denver-Audio-Playing') == '1'
            volume = response.headers.get('X-Denver-Audio-Volume')
            self.audio_volume = tuple(map(int, volume.split('/'))) if volume else None
            if response.status == 204:
                return None
            frame = response.read(FRAME_SIZE + 1)
            panel = fit_frame(frame)
            self.sequence = int(response.headers['X-Frame-Sequence'])
            return panel

    def touch(self, x, y, pressed):
        if pressed and (self.last_point is not None or LEFT <= x < LEFT + FIT_W):
            relative_x = min(FIT_W - 1, max(0, x - LEFT))
            point = ((relative_x * SOURCE_W + SOURCE_W // 2) // FIT_W,
                     (y * SOURCE_H + SOURCE_H // 2) // PANEL_H)
            if point == self.last_point:
                return None
            self.last_point = point
        elif not pressed and self.last_point is not None:
            point, self.last_point = self.last_point, None
        else:
            return None
        event = {'x': point[0], 'y': point[1], 'down': pressed}
        with self._request('/touch', json.dumps(event).encode()):
            return event

    def button(self, action):
        if not self.buttons_enabled or action not in BUTTONS:
            raise ValueError('Button input requires the Denver emulator firmware')
        with self._request('/touch', json.dumps({'button': action}).encode()):
            pass


def upstream_module(storage):
    spec = importlib.util.spec_from_file_location('lyra_upstream_emulator', UPSTREAM / 'scripts' / 'emulator.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    module.STORAGE_ROOT = storage
    module.SD_PATH = storage / 'virtual-sd.img'
    module.FLASH_PATH = storage / 'internal-flash.bin'
    module.FIRMWARE_HASH_PATH = storage / 'firmware.sha256'
    return module


def imported_card_storage(buttons):
    with DENVER_SD_IMAGE.open('rb') as image:
        fingerprint = hashlib.file_digest(image, 'sha256').hexdigest()
        profile = ROOT / '.emulator-denver-sd' / f'{"buttons" if buttons else "reference"}-{fingerprint[:20]}'
        profile.mkdir(parents=True, exist_ok=True)
        target = profile / 'virtual-sd.img'
        if not target.is_file():
            image.seek(0)
            with tempfile.TemporaryDirectory(dir=profile) as temp:
                copy = Path(temp) / 'virtual-sd.img'
                with copy.open('wb') as output:
                    shutil.copyfileobj(image, output)
                try:
                    target.hardlink_to(copy)
                except FileExistsError:
                    pass
        return profile


def volume_profile(storage, firmware):
    """Copy the previous emulator profile and replace its known OTA-0 app."""
    profile = storage.with_name(storage.name + '-volume')
    if profile.exists():
        return profile
    with tempfile.TemporaryDirectory(dir=profile.parent) as temp:
        target = Path(temp) / 'profile'
        target.mkdir()
        card = storage / 'virtual-sd.img'
        if card.is_file():
            shutil.copyfile(card, target / card.name)
        flash, fingerprint = storage / 'internal-flash.bin', storage / 'firmware.sha256'
        if flash.is_file() and fingerprint.is_file() and PREVIOUS_BUTTON_FIRMWARE.is_file():
            old = PREVIOUS_BUTTON_FIRMWARE.read_bytes()
            old_hash = hashlib.sha256(old).hexdigest()
            new = firmware.read_bytes()
            persisted = flash.read_bytes()
            app = 0x20000
            ota1 = 0x790000
            # The stock emulator may mark OTA-0 valid after boot.
            ota0_selected = (persisted[0x19000:0x19004] in (b'\x01\x00\x00\x00', b'\xff' * 4)
                             and persisted[0x1a000:0x1a020] == b'\xff' * 32
                             and persisted[ota1:ota1 + 4] == b'\xff' * 4)
            if (fingerprint.read_text().strip() == old_hash and len(persisted) == 16 * 1024 * 1024
                    and new[:app] == old[:app] and ota0_selected
                    and persisted[app:len(old)] == old[app:] and max(len(old), len(new)) <= ota1):
                end = max(len(new), len(old))
                (target / flash.name).write_bytes(
                    persisted[:app] + new[app:] + b'\xff' * (end - len(new)) + persisted[end:])
                (target / fingerprint.name).write_text(hashlib.sha256(new).hexdigest())
        target.rename(profile)
    return profile


def serve(args):
    storage = BUTTON_STORAGE if args.buttons else STORAGE
    if args.denver_sd:
        if not DENVER_SD_IMAGE.is_file():
            raise FileNotFoundError('Run sd_import.py first to create the Denver card snapshot')
        storage = imported_card_storage(args.buttons)
        print(f'Using imported Denver SD files in {storage}', flush=True)
    firmware = (args.firmware or (BUTTON_FIRMWARE if args.buttons else FIRMWARE)).resolve()
    if not firmware.is_file():
        raise FileNotFoundError(f'Build the merged Lyra firmware first: {firmware}')
    if firmware == BUTTON_FIRMWARE:
        storage = volume_profile(storage, firmware)
    upstream = upstream_module(storage)
    storage.mkdir(exist_ok=True)
    if not upstream.SD_PATH.is_file():
        temporary = upstream.SD_PATH.with_suffix('.tmp')
        try:
            tracks = sorted((ROOT.parent / 'AUDIO').glob('0[456]*.WAV'))
            subprocess.run(['node', str(ROOT / 'seed_card.mjs'), str(temporary), *map(str, tracks)], check=True)
            temporary.replace(upstream.SD_PATH)
        finally:
            temporary.unlink(missing_ok=True)

    frame = None
    digest = None
    sequence = 0
    touch = deque(maxlen=128)
    lock = threading.Lock()
    audio_state = {'track': None, 'playing': False, 'seq': 0, 'last_play_line': None, 'volume': None}
    js = (upstream.APP_ROOT / 'app.js').read_bytes() + b'\n' + (ROOT / 'emulator_relay.js').read_bytes()
    results = ROOT / 'results'
    results.mkdir(exist_ok=True)
    timestamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    log = results / f'{timestamp}-emulator.jsonl'

    class Handler(upstream.EmulatorHandler):
        def _local_request(self):
            expected = f'127.0.0.1:{self.server.server_port}'
            return self.headers.get('Host') == expected and self.headers.get('Origin') in (None, f'http://{expected}')

        def _handle_get(self):
            if not self._local_request():
                self._send_text(403, 'Use the loopback address printed by the relay')
                return
            path = urlsplit(self.path)
            if path.path == '/app.js':
                self._send(200, js, 'text/javascript; charset=utf-8')
                return
            if not path.path.startswith('/denver/'):
                super()._handle_get()
                return
            if self.headers.get('X-Lyra-Bridge') != '1':
                self._send_text(403, 'Bridge request header required')
                return
            if path.path == '/denver/touch' and self.command == 'GET':
                with lock:
                    body = json.dumps(list(touch)).encode()
                    touch.clear()
                self._send(200, body, 'application/json')
            elif path.path == '/denver/frame':
                query = parse_qs(path.query)
                after = int(query.get('after', ['0'])[0])
                with lock:
                    body, number = frame, sequence
                    a_track = audio_state['track']
                    a_seq = audio_state['seq']
                    a_play = audio_state['playing']
                    a_volume = audio_state['volume']
                headers = {
                    'X-Frame-Sequence': number,
                    'X-Denver-Buttons': int(args.buttons),
                    'X-Denver-Audio-Track': quote(a_track or ''),
                    'X-Denver-Audio-Seq': a_seq,
                    'X-Denver-Audio-Playing': int(a_play),
                    'X-Denver-Audio-Volume': a_volume or '',
                }
                if body is None or number <= after or query.get('metadata') == ['1']:
                    self._send(204, extra_headers=headers)
                else:
                    self._send(200, body, 'application/octet-stream', extra_headers=headers)
            else:
                self._send_text(404, 'Not found')

        def do_POST(self):
            nonlocal frame, digest, sequence
            if not self._local_request():
                self._send_text(403, 'Use the loopback address printed by the relay')
                return
            path = urlsplit(self.path).path
            if not path.startswith('/denver/'):
                super().do_POST()
                return
            if self.headers.get('X-Lyra-Bridge') != '1':
                self._send_text(403, 'Bridge request header required')
                return
            try:
                length = self._content_length()
                if path == '/denver/frame' and length == FRAME_SIZE:
                    body = self._read_exact(length)
                    if not body.startswith(FRAME_HEADER):
                        raise ValueError('Unexpected emulator framebuffer format')
                    fingerprint = hashlib.sha256(body).digest()
                    with lock:
                        if digest != fingerprint:
                            digest = fingerprint
                            frame = body
                            sequence += 1
                            if sequence == 1:
                                print('Lyra emitted its first 320×480 frame. Ready for Denver USB.', flush=True)
                elif path == '/denver/touch' and 0 < length <= 256:
                    point = json.loads(self._read_exact(length))
                    if 'button' in point:
                        action = point['button']
                        if not args.buttons or action not in BUTTONS:
                            raise ValueError('Invalid or disabled Denver button')
                        event = {'button': action}
                    else:
                        x, y, down = point['x'], point['y'], point['down']
                        if type(x) is not int or type(y) is not int or type(down) is not bool or not (
                                0 <= x < SOURCE_W and 0 <= y < SOURCE_H):
                            raise ValueError('Invalid touch point')
                        event = {'x': x, 'y': y, 'down': down}
                    with lock:
                        touch.append(event)
                elif path == '/denver/log' and 0 < length <= 110000:
                    lines = json.loads(self._read_exact(length))
                    if not isinstance(lines, list) or len(lines) > 50 or not all(isinstance(s, str) for s in lines):
                        raise ValueError('Invalid emulator log')
                    with lock, log.open('a', encoding='utf-8') as stream:
                        for line in lines:
                            record = {'utc': datetime.now(timezone.utc).isoformat(), 'line': line}
                            print(json.dumps(record), file=stream)
                            for value, limit in re.findall(r'lyra\.audio: Denver volume: (\d+)/(\d+)', line):
                                if 0 <= int(value) <= int(limit) <= 100 and int(limit) > 0:
                                    audio_state['volume'] = f'{value}/{limit}'
                            m = re.search(r'lyra\.audio: playing /sdcard/(.+?) \(\d+ Hz, \d+ channel, \d+-bit\)', line)
                            if m and line.strip() != audio_state['last_play_line']:
                                track_name = m.group(1)
                                audio_state['last_play_line'] = line.strip()
                                audio_state['track'] = track_name
                                audio_state['playing'] = True
                                audio_state['seq'] += 1
                                print(f'Lyra audio playing: {track_name} (seq={audio_state["seq"]})', flush=True)
                            elif 'timed out stopping I2S output task' in line or ('stop' in line.lower() and 'lyra.audio' in line):
                                if audio_state['playing']:
                                    audio_state['playing'] = False
                                    audio_state['seq'] += 1
                                    print(f'Lyra audio stopped (seq={audio_state["seq"]})', flush=True)
                else:
                    raise ValueError('Unexpected relay request')
                self._send(204)
            except (BrokenPipeError, ConnectionResetError):
                pass
            except (TypeError, ValueError, KeyError) as error:
                self._send_text(400, str(error))

    try:
        server = upstream.EmulatorServer(('127.0.0.1', args.port), Handler, firmware)
    except OSError as error:
        if error.errno != errno.EADDRINUSE:
            raise
        raise SystemExit(
            f'Port {args.port} is already in use. Stop the old relay, or choose another --port '
            'and pass the same number to run.py --emulator-port.'
        ) from None

    with server:
        url = f'http://127.0.0.1:{server.server_port}/'
        print(f'Lyra emulator: {url}\nEmulator log: {log}', flush=True)
        if not args.no_browser:
            webbrowser.open(url, new=2)
        try:
            server.serve_forever(poll_interval=.2)
        except KeyboardInterrupt:
            print('Lyra emulator relay stopped.', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--firmware', type=Path)
    parser.add_argument('--buttons', action='store_true', help='Use the Denver button-enabled Lyra firmware')
    parser.add_argument('--denver-sd', action='store_true', help='Use the latest native Denver SD import')
    parser.add_argument('--port', type=int, default=PORT)
    parser.add_argument('--no-browser', action='store_true')
    serve(parser.parse_args())

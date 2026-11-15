"""Stock Denver MP3 backend traced from the built-in Audio Player."""
import struct

from denver_ram_hello_trial import read_mem
from sd_audio import CALLBACK_ADDR

ENTRIES = {
    'mp3_init': 0x02064C54,
    'mp3_start': 0x020652E4,
    'mp3_service': 0x020652A4,
    'mp3_stop': 0x02065110,
    'mp3_release': 0x02064DC0,
}
CONTEXT = 0x020A31A0
BUFFERS = 0x020A0450
QUEUE_DEPTH = 0x020A31A6
PLAYING = 1
END_OF_TRACK = 2
DMA_CALLBACK = 0x02064A70


class StockMP3:
    def __init__(self, native):
        self.native = native
        self.owns_context = False
        self.started = False

    def initialize(self, slot):
        cam = self.native.cam
        if read_mem(cam, CONTEXT, 4) != bytes(4) or read_mem(cam, BUFFERS, 12) != bytes(12):
            raise ValueError('The stock audio player already owns the Denver decoder')
        if self.native.call('sd_size', slot) <= 4096:
            raise ValueError('MP3 is too short for the stock decoder input buffer')
        self.owns_context = True
        # Match the stock Audio Player's setup at 0x02014240.
        self.native.expect(0, 'mp3_init', 64, 2304, 4096)

    def start(self, slot, volume):
        self.started = True
        self.native.expect(0, 'audio_play_stop')
        self.native.expect(0, 'audio_set_cb', 0)
        self.native.call('mp3_start', slot, volume)
        self.native.expect(PLAYING, 'audio_status')
        if read_mem(self.native.cam, CALLBACK_ADDR, 4) != struct.pack('<I', DMA_CALLBACK):
            raise ValueError('The stock MP3 decoder did not start the audio output')

    def service(self):
        return self.native.call('mp3_pump') != END_OF_TRACK

    def stop(self):
        if self.owns_context:
            if self.started:
                self.native.call('mp3_stop')
            self.native.call('mp3_release')
            self.owns_context = self.started = False

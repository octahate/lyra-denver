#include "denver_audio.h"
#include "denver_board.h"
#include "denver_sd.h"
#include "denver_spectrum.h"

#include <string.h>

enum {
    MP3_INIT = 0x02064c54,
    MP3_START = 0x020652e4,
    MP3_SERVICE = 0x020652a4,
    MP3_STOP = 0x02065110,
    MP3_RELEASE = 0x02064dc0,
    MP3_PAUSE = 0x020650d8,
    MP3_RESUME = 0x02064e64,
    MP3_DURATION_SECONDS = 0x0206524c,
    MP3_STATUS = 0x02065154,
    MP3_RESET_RING = 0x020646ac,
    MP3_BIND = 0x02065640,
    MP3_REFILL = 0x020648dc,
    MP3_SET_BITSTREAM = 0x02065908,
    MP3_DECODED_FRAME = 0x02064efc,
    MP3_DECODE_DONE = 0x020647c8,
    MP3_WATCHDOG = 0x0203a788,
    SD_TELL = 0x020706b8,
    MP3_INPUT = 0x020a3188,
    MP3_CONTEXT = 0x020a31a0,
    MP3_BUFFERS = 0x020a0450,
    MP3_QUEUE = 0x020a31a6,
    MP3_DMA = 0x02064a70,
    DAC_CALLBACK = 0x0209e960,
    DAC_VOLUME = 0x0209e964,
    DAC_SET_CALLBACK = 0x0204566c,
    DAC_SET_VOLUME = 0x020455e4,
    DAC_STOP = 0x020455b8,
    MP3_BIT_RATE_OFFSET = 2664,
    MP3_SAMPLE_RATE_OFFSET = 2668,
    MP3_BITSTREAM_OFFSET = 20,
    MP3_AUDIO_START_OFFSET = 29900,
    MP3_PCM_CALLBACK_OFFSET = 29864,
    MP3_GAIN_OFFSET = 29904,
    MP3_FRAMES_STARTED_OFFSET = 29908,
    MP3_OUTPUT_FRAME_SIZE_OFFSET = 29912,
    MP3_FRAME_SIZE_OFFSET = 29892,
    MP3_FIRST_DMA_OFFSET = 29916,
    MP3_STATE_OFFSET = 29917,
    MP3_INPUT_BYTES = 4096,
};

enum {
    START_BUSY = 1,
    START_SD_OPEN,
    START_FILE_SIZE,
    START_DECODER_INIT,
    START_STOCK_GAIN,
    START_OUTPUT,
};

volatile struct denver_audio_trace denver_audio_trace;
volatile struct denver_mp3_start_trace denver_mp3_start_trace;
unsigned denver_debug_flags;

unsigned denver_set_debug_flags(unsigned flags)
{
    denver_debug_flags = flags;
    return flags;
}

void denver_audio_trace_refill(uint32_t started)
{
    if (!(denver_debug_flags & DENVER_DEBUG_TRACE)) return;
    const uint32_t elapsed = denver_ticks() - started;
    ++denver_audio_trace.refill_count;
    if (elapsed > denver_audio_trace.refill_max_ms)
        denver_audio_trace.refill_max_ms = elapsed;
}

static int file_slot = -1;
static uint32_t previous_callback;
static bool owns_decoder;
static bool owns_output;
static struct denver_mp3_diagnostics diagnostics;
static uint32_t track_duration_ms;
static uint32_t seek_bytes;
static uint8_t seek_table[100];
static bool has_seek_table;
static uint32_t last_service_tick;
static bool service_seen;
static unsigned active_ring_frames;

static unsigned output_decoded_frame(void *source, void *header, uint8_t *frame)
{
    return ((unsigned (*)(void *, void *, void *))(uintptr_t)MP3_DECODED_FRAME)(
        source, header, frame);
}

static bool service_decoder(bool drawing);

// The stock file-backed decoder shares this six-word record with its refill routine.
struct mp3_input {
    int32_t slot;
    uint32_t memory_source, file_size, bytes_fetched;
    void *buffer;
    uint32_t buffer_bytes;
};
#if defined(__or1k__)
_Static_assert(sizeof(struct mp3_input) == 24, "Denver MP3 input record size");
#endif

struct denver_mp3_diagnostics denver_mp3_read_diagnostics(void) { return diagnostics; }

static bool start_failed(uint8_t reason)
{
    diagnostics.last_start_failure = reason;
    denver_mp3_stop();
    return false;
}

unsigned denver_dac_gain(uint8_t volume_percent)
{
    const unsigned volume = volume_percent > 100 ? 100 : volume_percent;
    // Perceptually linear audio taper (quadratic volume curve)
    const unsigned curved = (volume * volume + 50) / 100;
    unsigned g = (curved * 90 + 50) / 100;
    if (g == 0 && volume) g = 1;
    if (g > 90) g = 90;
    return g;
}

void denver_dac_ramp(unsigned target_gain)
{
    if (target_gain > 90) target_gain = 90;
    unsigned cur = *(volatile const uint8_t *)(uintptr_t)DAC_VOLUME;
    if (cur > 90) cur = 90;
    if (cur == target_gain) {
        ((int (*)(unsigned))(uintptr_t)DAC_SET_VOLUME)(target_gain);
        return;
    }
    while (cur != target_gain) {
        if (cur < target_gain) {
            cur = (target_gain - cur > 5u) ? cur + 5u : target_gain;
        } else {
            cur = (cur - target_gain > 5u) ? cur - 5u : target_gain;
        }
        ((int (*)(unsigned))(uintptr_t)DAC_SET_VOLUME)(cur);
        // Brief ~0.5 ms settle per step to eliminate audible DAC step clicks.
        for (volatile unsigned spin = 0; spin < 4500u; ++spin) {}
    }
}

void denver_mp3_stop(void)
{
    denver_spectrum_reset();
    track_duration_ms = 0;
    has_seek_table = false;
    active_ring_frames = 0;
    if (owns_output) {
        denver_dac_ramp(0);
        ((void (*)(void))(uintptr_t)MP3_STOP)();
        ((int (*)(uint32_t))(uintptr_t)DAC_SET_CALLBACK)(previous_callback);
        ((void (*)(void))(uintptr_t)MP3_STOP)();
        owns_output = false;
    }
    if (owns_decoder) ((void (*)(void))(uintptr_t)MP3_RELEASE)();
    owns_decoder = false;
    if (file_slot >= 0) {
        denver_sd_close(file_slot);
        file_slot = -1;
    }
}

static uint32_t stock_duration_ms(void)
{
    const uint32_t context = *(volatile const uint32_t *)(uintptr_t)MP3_CONTEXT;
    if (!context || !*(volatile const uint32_t *)(uintptr_t)(context + MP3_BIT_RATE_OFFSET) ||
        denver_sd_size(file_slot) > (int)(UINT32_MAX / 8u))
        return 0;
    const uint32_t seconds = ((uint32_t (*)(void))(uintptr_t)MP3_DURATION_SECONDS)();
    return seconds <= UINT32_MAX / 1000u ? seconds * 1000u : UINT32_MAX;
}

static unsigned frame_length(const uint8_t *header, uint32_t *sample_rate);

static uint32_t big_endian_word(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 |
           (uint32_t)bytes[2] << 8 | bytes[3];
}

static void read_seek_header(uint32_t file_size)
{
    uint8_t header[152];
    if (denver_sd_read(file_slot, header, 10) != 10)
        return;
    uint32_t offset = 0;
    if (!memcmp(header, "ID3", 3)) {
        if ((header[6] | header[7] | header[8] | header[9]) & 0x80)
            return;
        offset = 10 + ((uint32_t)header[6] << 21) + ((uint32_t)header[7] << 14) +
                 ((uint32_t)header[8] << 7) + header[9];
        if (header[3] == 4 && (header[5] & 0x10))
            offset += 10;
    }
    if (offset >= file_size || denver_sd_seek(file_slot, (int32_t)offset) != (int32_t)offset)
        return;
    const int count = denver_sd_read(file_slot, header, sizeof(header));
    uint32_t rate;
    if (count != (int)sizeof(header))
        return;
    const unsigned frame_bytes = frame_length(header, &rate);
    if (!frame_bytes)
        return;
    const bool mpeg1 = (header[1] & 0x18) == 0x18;
    const bool mono = (header[3] & 0xc0) == 0xc0;
    const unsigned xing_offset = 4 + (mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17));
    const uint8_t *xing = header + xing_offset;
    const bool variable = !memcmp(xing, "Xing", 4);
    uint32_t frames = 0;
    if (xing_offset + 12 <= frame_bytes && (variable || !memcmp(xing, "Info", 4))) {
        const uint32_t flags = big_endian_word(xing + 4);
        if (flags & 1)
            frames = big_endian_word(xing + 8);
        if (variable && frames && (flags & 7) == 7 &&
            xing_offset + 16 + sizeof(seek_table) <= frame_bytes) {
            const uint32_t bytes = big_endian_word(xing + 12);
            const uint8_t *table = xing + 16;
            if (bytes && bytes <= file_size - offset &&
                xing_offset + 16 + sizeof(seek_table) <= sizeof(header)) {
                has_seek_table = true;
                for (unsigned i = 1; i < sizeof(seek_table); ++i) {
                    if (table[i] < table[i - 1])
                        has_seek_table = false;
                }
                if (has_seek_table) {
                    memcpy(seek_table, table, sizeof(seek_table));
                    seek_bytes = bytes;
                }
            }
        }
    } else if (frame_bytes >= 54 && !memcmp(header + 36, "VBRI", 4)) {
        frames = big_endian_word(header + 50);
    }
    const uint64_t duration = (uint64_t)frames * (mpeg1 ? 1152000u : 576000u) / rate;
    if (duration && duration <= UINT32_MAX)
        track_duration_ms = (uint32_t)duration;
    else
        has_seek_table = false;
}

bool denver_mp3_start(const char *path, uint8_t volume_percent)
{
    denver_mp3_stop();
    denver_mp3_start_trace = (struct denver_mp3_start_trace){0};
    denver_audio_trace.mp3_slots = 0;
    diagnostics.last_start_failure = 0;
    volatile const uint32_t *buffers = (volatile const uint32_t *)(uintptr_t)MP3_BUFFERS;
    if (!path || !*path || *(volatile const uint32_t *)(uintptr_t)MP3_CONTEXT ||
        buffers[0] || buffers[1] || buffers[2])
        return start_failed(START_BUSY);

    const int slot = denver_sd_open(path);
    if (slot < 0 || slot > 3)
        return start_failed(START_SD_OPEN);
    file_slot = slot;
    const int file_size = denver_sd_size(slot);
    if (file_size <= MP3_INPUT_BYTES)
        return start_failed(START_FILE_SIZE);
    read_seek_header((uint32_t)file_size);

    // Leave room for the stock decoder's fixed allocations before sizing its PCM ring.
    const uint32_t free_bytes = denver_heap_largest_free();
    denver_mp3_start_trace.heap_bytes = free_bytes;
    static const unsigned candidates[] = {16, 12, 10, 8, 6, 4, 2};
    unsigned ring_frames = 0;
    for (unsigned i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
        const unsigned slots = candidates[i];
        // Stock MP3_INIT fixed allocations: 4608 (frame) + 29920 (ctx) + 8192 (input) = 42720 B.
        if (free_bytes < slots * DENVER_MP3_FRAME_BYTES + 43008u) continue;
        ++denver_mp3_start_trace.attempts;
        const int result = ((int (*)(unsigned, unsigned, unsigned))(uintptr_t)MP3_INIT)(
            slots, DENVER_MP3_FRAME_BYTES, MP3_INPUT_BYTES);
        denver_mp3_start_trace.init_result = (uint32_t)result;
        if (result == 0) {
            owns_decoder = true;
            ring_frames = slots;
            break;
        }
        ((void (*)(void))(uintptr_t)MP3_RELEASE)();
    }
    if (!ring_frames) return start_failed(START_DECODER_INIT);
    active_ring_frames = ring_frames;
    denver_audio_trace.mp3_slots = ring_frames;
    previous_callback = *(volatile const uint32_t *)(uintptr_t)DAC_CALLBACK;

    owns_output = true;
    ((void (*)(void))(uintptr_t)MP3_STOP)();
    ((int (*)(uint32_t))(uintptr_t)DAC_SET_CALLBACK)(0);
    // Start muted at gain 0 and ramp up smoothly after priming to eliminate clicks.
    ((void (*)(int, unsigned))(uintptr_t)MP3_START)(slot, 0);
    denver_mp3_start_trace.stock_status = ((unsigned (*)(void))(uintptr_t)MP3_STATUS)();
    denver_mp3_start_trace.stock_callback = *(volatile const uint32_t *)(uintptr_t)DAC_CALLBACK;
    if (denver_mp3_start_trace.stock_status != 1 || denver_mp3_start_trace.stock_callback != MP3_DMA)
        return start_failed(START_OUTPUT);
    const uint32_t context = *(volatile const uint32_t *)(uintptr_t)MP3_CONTEXT;
    *(volatile uint32_t *)(uintptr_t)(context + MP3_PCM_CALLBACK_OFFSET) =
        (uint32_t)(uintptr_t)output_decoded_frame;
    if (!track_duration_ms)
        track_duration_ms = stock_duration_ms();
    service_seen = false;
    // Pre-fill the MP3 ring immediately so UI redraws right after start don't starve DMA.
    service_decoder(false);
    if (volume_percent)
        denver_dac_ramp(denver_dac_gain(volume_percent));
    return true;
}

static unsigned frame_length(const uint8_t *header, uint32_t *sample_rate)
{
    static const uint16_t mpeg1[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const uint16_t mpeg2[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    static const uint32_t base_rates[] = {44100, 48000, 32000};
    const unsigned version = (header[1] >> 3) & 3;
    const unsigned rate_index = (header[2] >> 2) & 3;
    const unsigned bitrate = header[2] >> 4;
    if (header[0] != 0xff || (header[1] & 0xe6) != 0xe2 || version == 1 ||
        rate_index == 3 || bitrate == 0 || bitrate == 15)
        return 0;
    *sample_rate = base_rates[rate_index] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    const unsigned bits = version == 3 ? mpeg1[bitrate] * 144000u : mpeg2[bitrate] * 72000u;
    return bits / *sample_rate + ((header[2] >> 1) & 1);
}

static int32_t find_seek_frame(uint32_t start, uint32_t target, uint32_t maximum, uint32_t sample_rate)
{
    uint8_t scan[MP3_INPUT_BYTES];
    const int32_t cursor = ((int32_t (*)(int, unsigned))(uintptr_t)SD_TELL)(file_slot, 0);
    if (cursor < 0)
        return -1;
    int32_t offset = -1;
    if (denver_sd_seek(file_slot, (int32_t)start) == (int32_t)start) {
        const int count = denver_sd_read(file_slot, scan, sizeof(scan));
        if (count <= (int)sizeof(scan)) {
            for (int i = 0; i + 4 <= count && start + (unsigned)i <= maximum; ++i) {
                uint32_t rate, next_rate;
                const unsigned bytes = frame_length(scan + i, &rate);
                if (bytes && rate == sample_rate && (unsigned)i + bytes + 4 <= (unsigned)count &&
                    frame_length(scan + i + bytes, &next_rate) && next_rate == sample_rate) {
                    offset = (int32_t)(start + (unsigned)i);
                    if ((uint32_t)offset >= target)
                        break;
                }
            }
        }
    }
    return denver_sd_seek(file_slot, cursor) == cursor ? offset : -1;
}

static uint32_t seek_byte_at(uint32_t position, uint32_t duration, uint32_t audio_bytes)
{
    if (!has_seek_table)
        return (uint32_t)((uint64_t)audio_bytes * position / duration);
    const uint32_t scaled = (uint32_t)((uint64_t)position * 10000 / duration);
    const unsigned index = scaled / 100;
    if (index == sizeof(seek_table))
        return seek_bytes;
    const unsigned first = seek_table[index];
    const unsigned next = index + 1 < sizeof(seek_table) ? seek_table[index + 1] : 256;
    const unsigned fraction = first * 100 + (next - first) * (scaled % 100);
    return (uint32_t)((uint64_t)seek_bytes * fraction / 25600);
}

static uint32_t seek_time_at(uint32_t offset, uint32_t duration, uint32_t audio_bytes)
{
    if (!has_seek_table)
        return (uint32_t)((uint64_t)offset * duration / audio_bytes);
    if (!offset)
        return 0;
    uint32_t first = 0, last = duration;
    while (first < last) {
        const uint32_t middle = first + (last - first) / 2;
        if (seek_byte_at(middle, duration, audio_bytes) < offset)
            first = middle + 1;
        else
            last = middle;
    }
    return first;
}

static bool restart_decoder(uint32_t context, uint32_t offset, unsigned volume)
{
    struct mp3_input *input = (struct mp3_input *)(uintptr_t)MP3_INPUT;
    if (denver_sd_seek(file_slot, (int32_t)offset) != (int32_t)offset ||
        denver_sd_read(file_slot, input->buffer, MP3_INPUT_BYTES) != MP3_INPUT_BYTES)
        return false;
    volatile uint8_t *state = (volatile uint8_t *)(uintptr_t)context;
    *(volatile uint32_t *)(state + MP3_GAIN_OFFSET) = volume;
    *(volatile uint32_t *)(state + MP3_FRAMES_STARTED_OFFSET) = 0;
    *(volatile uint32_t *)(state + MP3_OUTPUT_FRAME_SIZE_OFFSET) =
        *(volatile uint32_t *)(state + MP3_FRAME_SIZE_OFFSET);
    state[MP3_FIRST_DMA_OFFSET] = 0;
    state[MP3_STATE_OFFSET] = 1;
    ((void (*)(void))(uintptr_t)MP3_RESET_RING)();
    // Match the stock start callback binding, then supply our aligned first block.
    ((void (*)(uint32_t, struct mp3_input *, uint32_t, uint32_t, uint32_t, uint32_t,
               uint32_t, uint32_t))(uintptr_t)MP3_BIND)(
        context, input, MP3_REFILL, 0, 0, (uint32_t)(uintptr_t)output_decoded_frame, MP3_DECODE_DONE, 0);
    input->buffer_bytes = MP3_INPUT_BYTES;
    input->bytes_fetched = offset + MP3_INPUT_BYTES;
    ((void (*)(uint32_t, void *, uint32_t))(uintptr_t)MP3_SET_BITSTREAM)(
        context + MP3_BITSTREAM_OFFSET, input->buffer, MP3_INPUT_BYTES);
    const uint32_t started = denver_ticks();
    for (unsigned i = 0; i < 32 && denver_ticks() - started < 300; ++i) {
        ((void (*)(void))(uintptr_t)MP3_WATCHDOG)();
        if (((unsigned (*)(void))(uintptr_t)MP3_SERVICE)() == 2)
            return false;
        if (*(volatile uint32_t *)(state + MP3_FRAMES_STARTED_OFFSET) &&
            *(volatile const uint32_t *)(uintptr_t)DAC_CALLBACK == MP3_DMA)
            return true;
    }
    return false;
}

bool denver_mp3_seek(uint32_t *position_ms, uint8_t volume_percent, bool paused)
{
    const uint32_t context = *(volatile const uint32_t *)(uintptr_t)MP3_CONTEXT;
    const uint32_t duration = denver_mp3_duration_ms();
    const uint32_t sample_rate = denver_mp3_sample_rate();
    if (!context || !duration || !sample_rate || *position_ms > duration)
        return false;
    const uint32_t audio_start = *(volatile const uint32_t *)(uintptr_t)(context + MP3_AUDIO_START_OFFSET);
    const int size = denver_sd_size(file_slot);
    if (size <= MP3_INPUT_BYTES || audio_start >= (uint32_t)size - MP3_INPUT_BYTES)
        return false;
    const uint32_t maximum = (uint32_t)size - MP3_INPUT_BYTES;
    const uint32_t audio_bytes = (uint32_t)size - audio_start;
    uint32_t estimate = *position_ms ? audio_start + seek_byte_at(*position_ms, duration, audio_bytes)
                                     : audio_start;
    if (estimate > maximum)
        estimate = maximum;
    uint32_t scan_start = estimate;
    if (maximum - estimate < MP3_INPUT_BYTES / 2) {
        scan_start = maximum - audio_start > MP3_INPUT_BYTES / 2
            ? maximum - MP3_INPUT_BYTES / 2 : audio_start;
    }
    const int32_t offset = find_seek_frame(scan_start, estimate, maximum, sample_rate);
    if (offset < 0)
        return false;

    denver_dac_ramp(0);
    ((void (*)(void))(uintptr_t)MP3_STOP)();
    ((int (*)(uint32_t))(uintptr_t)DAC_SET_CALLBACK)(0);
    if (!restart_decoder(context, (uint32_t)offset, 0) ||
        (paused && !denver_mp3_set_paused(true, volume_percent))) {
        return start_failed(START_OUTPUT);
    }
    if (!paused && volume_percent)
        denver_dac_ramp(denver_dac_gain(volume_percent));
    service_seen = false;
    *position_ms = seek_time_at((uint32_t)offset - audio_start, duration, audio_bytes);
    return true;
}

static bool service_decoder(bool drawing)
{
    if (!owns_output)
        return false;
    const unsigned status = ((unsigned (*)(void))(uintptr_t)MP3_STATUS)();
    if (status == 2)
        return true;
    if (status == 1) {
        const uint32_t now = denver_ticks();
        const uint32_t gap = now - last_service_tick;
        if (service_seen && gap > diagnostics.longest_service_gap_ms)
            diagnostics.longest_service_gap_ms = gap > UINT16_MAX ? UINT16_MAX : (uint16_t)gap;
        last_service_tick = now;
        const volatile uint16_t *queue = (const volatile uint16_t *)(uintptr_t)MP3_QUEUE;
        const unsigned queued = *queue;
        const bool queue_was_empty = service_seen && !queued;
        service_seen = true;
        // Use the full allocated ring; top off outside draw and decode up to 2 frames per strip during draw.
        const unsigned target = active_ring_frames > 1 ? active_ring_frames - 1 : 1;
        const unsigned limit = drawing ? 2 : target;
        for (unsigned i = 0; i < limit && *queue < target; ++i) {
            const uint32_t started = denver_debug_flags & DENVER_DEBUG_TRACE ? denver_ticks() : 0;
            const unsigned result = ((unsigned (*)(void))(uintptr_t)MP3_SERVICE)();
            denver_audio_trace_refill(started);
            if (result == 2) {
                denver_mp3_stop();
                return false;
            }
        }
        if (queue_was_empty && diagnostics.empty_refills != UINT8_MAX)
            ++diagnostics.empty_refills;
        return true;
    }
    denver_mp3_stop();
    return false;
}

bool denver_mp3_service(void)
{
    return service_decoder(false);
}

bool denver_mp3_service_during_draw(void)
{
    return service_decoder(true);
}

bool denver_mp3_set_paused(bool paused, uint8_t volume_percent)
{
    if (!owns_output)
        return false;
    const unsigned status = ((unsigned (*)(void))(uintptr_t)MP3_STATUS)();
    if (paused && status == 1) {
        denver_dac_ramp(0);
        ((void (*)(void))(uintptr_t)MP3_PAUSE)();
        ((int (*)(void))(uintptr_t)DAC_STOP)();
    } else if (!paused && status == 2) {
        // The stock resume routine reapplies its initial gain; mute immediately then ramp up.
        ((void (*)(void))(uintptr_t)MP3_RESUME)();
        ((int (*)(unsigned))(uintptr_t)DAC_SET_VOLUME)(0);
        denver_dac_ramp(denver_dac_gain(volume_percent));
        service_seen = false;
    }
    return ((unsigned (*)(void))(uintptr_t)MP3_STATUS)() == (paused ? 2u : 1u);
}

uint32_t denver_mp3_duration_ms(void)
{
    if (!track_duration_ms && owns_output)
        track_duration_ms = stock_duration_ms();
    return track_duration_ms;
}

uint32_t denver_mp3_position_ms(void)
{
    const uint32_t context = *(volatile const uint32_t *)(uintptr_t)MP3_CONTEXT;
    if (!owns_output || !context)
        return 0;
    const uint32_t frames = *(volatile const uint32_t *)(uintptr_t)(context + MP3_FRAMES_STARTED_OFFSET);
    const uint32_t frame_bytes = *(volatile const uint32_t *)(uintptr_t)(context + MP3_OUTPUT_FRAME_SIZE_OFFSET);
    const uint32_t sample_rate = *(volatile const uint32_t *)(uintptr_t)(context + MP3_SAMPLE_RATE_OFFSET);
    if (!sample_rate || !frame_bytes)
        return 0;
    // The stock DAC frame size is in bytes of 16-bit mono PCM.
    return (uint32_t)(((uint64_t)frames * frame_bytes * 1000ULL) / (sample_rate * 2u));
}

uint32_t denver_mp3_sample_rate(void)
{
    const uint32_t context = *(volatile const uint32_t *)(uintptr_t)MP3_CONTEXT;
    if (!owns_output || !context)
        return 0;
    return *(volatile const uint32_t *)(uintptr_t)(context + MP3_SAMPLE_RATE_OFFSET);
}

void denver_mp3_set_volume(uint8_t volume_percent)
{
    if (owns_output && ((unsigned (*)(void))(uintptr_t)MP3_STATUS)() == 1)
        ((int (*)(unsigned))(uintptr_t)DAC_SET_VOLUME)(denver_dac_gain(volume_percent));
}

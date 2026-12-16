#include "denver_wav.h"
#include "denver_aac.h"
#include "denver_alac.h"
#include "denver_audio.h"
#include "denver_board.h"
#include "denver_flac.h"
#include "denver_sd.h"
#include "denver_spectrum.h"

#include <string.h>

enum { MAX_BLOCK_BYTES = 4096, MIN_BLOCK_BYTES = 1024, MAX_SLOTS = 6, MIN_SLOTS = 4, INPUT_BYTES = 4096 };
enum { PCM_BLOCK_BYTES = 8192 };
enum { BATCH_TEST_BYTES = 16 * 1024 };
enum { DAC_START = 0x0204550c, DAC_STOP = 0x020455b8, DAC_GAIN = 0x020455e4,
       DAC_RELOAD = 0x02045648, DAC_CALLBACK = 0x0204566c,
       STOCK_CALLBACK = 0x0209e960, STOCK_GAIN = 0x0209e964, DCACHE_SYNC = 0x02039bd4 };
enum format { PCM, FLAC, ALAC, AAC };
enum { PCM_OPEN = 1, PCM_HEADER, PCM_MEMORY, PCM_POSITION, PCM_READ, PCM_OUTPUT };

volatile uint32_t denver_pcm_failures[4];
static uint32_t pcm_missed[4];
volatile uint32_t denver_flac_slots;
volatile uint32_t denver_flac_max_fill_ms;
volatile uint32_t denver_alac_slots, denver_alac_block_bytes, denver_alac_max_fill_ms;
volatile uint32_t denver_aac_slots, denver_aac_block_bytes, denver_aac_max_fill_ms;
volatile uint32_t denver_pcm_ram_silence_runs;
volatile uint32_t denver_pcm_batch_reads;

static struct {
    int file;
    enum format format;
    uint32_t offset, total, rate, cursor;
    unsigned channels, bytes;
    bool big, unsigned_8, paused, owns_output, ram_silence, batch_test;
    uint8_t *buffers[MAX_SLOTS], *input;
    bool separate_buffers;
    uint32_t input_used, input_valid, source_remaining;
    uint32_t previous_callback;
    uint8_t volume;
    uint32_t block_bytes, slots, sizes[MAX_SLOTS];
    volatile unsigned filled, queued;
    volatile bool drained;
    volatile unsigned missed_reload;
} pcm = {.file = -1};

static uint32_t integer(const uint8_t *p, unsigned n, bool big)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < n; ++i) value = (value << 8) | p[big ? i : n - i - 1];
    return value;
}

static bool suffix(const char *path, const char *ext)
{
    const char *dot = path ? strrchr(path, '.') : NULL;
    if (!dot) return false;
    while (*dot && *ext) {
        char ch = *dot++;
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        if (ch != *ext++) return false;
    }
    return !*dot && !*ext;
}

const char *denver_pcm_format(const char *path)
{
    if (suffix(path, ".wav")) return "WAV";
    if (suffix(path, ".aif") || suffix(path, ".aiff") || suffix(path, ".aifc")) return "AIFF";
    if (suffix(path, ".flac") || suffix(path, ".fla")) return "FLAC";
    if (suffix(path, ".alac") || suffix(path, ".ala")) return "ALAC";
    if (suffix(path, ".m4a")) return "M4A";
    if (suffix(path, ".aac")) return "AAC";
    return NULL;
}

bool denver_wav_name(const char *path) { return denver_pcm_format(path) != NULL; }

static bool read_at(uint32_t offset, void *buffer, uint32_t length)
{
    return denver_sd_seek(pcm.file, (int32_t)offset) == (int32_t)offset &&
           denver_sd_read(pcm.file, buffer, length) == (int)length;
}

static bool supported_rate(uint32_t rate)
{
    static const uint16_t rates[] = {8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000};
    for (unsigned i = 0; i < sizeof(rates) / sizeof(rates[0]); ++i)
        if (rate == rates[i]) return true;
    return false;
}

static uint32_t aiff_rate(const uint8_t *p)
{
    const unsigned exponent = integer(p, 2, true);
    const uint32_t high = integer(p + 2, 4, true);
    if (exponent < 16395 || exponent > 16398 || !(high & 0x80000000u)) return 0;
    const unsigned shift = 16414 - exponent;
    if (integer(p + 6, 4, true) || (high & ((1u << shift) - 1))) return 0;
    return high >> shift;
}

static bool pcm_header(void)
{
    const int size = denver_sd_size(pcm.file);
    uint8_t hdr[24];
    if (size < 12 || !read_at(0, hdr, 12)) return false;
    const bool aiff = !memcmp(hdr, "FORM", 4);
    const bool aifc = aiff && !memcmp(hdr + 8, "AIFC", 4);
    if (aiff ? !aifc && memcmp(hdr + 8, "AIFF", 4)
             : memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4))
        return false;
    const uint32_t length = integer(hdr + 4, 4, aiff);
    if (length < 4 || length > (uint32_t)size - 8) return false;
    const uint32_t end = length + 8;
    uint32_t data_bytes = 0, declared = 0;
    bool format_found = false;
    bool ram_silence_marker = false;
    bool batch_marker = false;
    pcm.big = aiff;
    for (uint32_t at = 12; at <= end && end - at >= 8;) {
        if (!read_at(at, hdr, 8)) return false;
        const uint32_t chunk = integer(hdr + 4, 4, aiff);
        const uint32_t body = at + 8;
        if (chunk > end - body) return false;
        if (!format_found && !memcmp(hdr, aiff ? "COMM" : "fmt ", 4)) {
            const unsigned need = aifc ? 22 : aiff ? 18 : 16;
            if (chunk < need || !read_at(body, hdr, need)) return false;
            unsigned bits;
            if (aiff) {
                pcm.channels = integer(hdr, 2, true);
                declared = integer(hdr + 2, 4, true);
                bits = integer(hdr + 6, 2, true);
                pcm.rate = aiff_rate(hdr + 8);
                if (aifc) {
                    pcm.big = memcmp(hdr + 18, "sowt", 4) != 0;
                    if (pcm.big && memcmp(hdr + 18, "NONE", 4) && memcmp(hdr + 18, "twos", 4))
                        return false;
                }
            } else {
                if (integer(hdr, 2, false) != 1) return false;
                pcm.channels = integer(hdr + 2, 2, false);
                pcm.rate = integer(hdr + 4, 4, false);
                bits = integer(hdr + 14, 2, false);
                if (integer(hdr + 12, 2, false) != pcm.channels * (bits / 8)) return false;
            }
            if ((pcm.channels != 1 && pcm.channels != 2) || !supported_rate(pcm.rate) ||
                (bits != 8 && bits != 16 && bits != 24 && bits != 32)) return false;
            pcm.bytes = bits / 8;
            pcm.unsigned_8 = !aiff && bits == 8;
            format_found = true;
        } else if (!aiff && chunk == 8 && !memcmp(hdr, "LYZS", 4)) {
            ram_silence_marker = read_at(body, hdr, 8) && !memcmp(hdr, "RAMZERO1", 8);
        } else if (!aiff && chunk == 8 && !memcmp(hdr, "LYZB", 4)) {
            batch_marker = read_at(body, hdr, 8) && !memcmp(hdr, "SDBATCH1", 8);
        } else if (!data_bytes && !memcmp(hdr, aiff ? "SSND" : "data", 4)) {
            unsigned skip = 0;
            if (aiff) {
                if (chunk < 8 || !read_at(body, hdr, 8)) return false;
                const uint32_t offset = integer(hdr, 4, true);
                if (offset > chunk - 8) return false;
                skip = 8 + offset;
            }
            pcm.offset = body + skip;
            data_bytes = chunk - skip;
        }
        if (format_found && data_bytes) break;
        at = body + chunk + (chunk & 1);
    }
    if (!format_found || !data_bytes) return false;
    const unsigned frame_bytes = pcm.channels * pcm.bytes;
    if (data_bytes % frame_bytes) return false;
    pcm.total = data_bytes / frame_bytes;
    // Explicit diagnostic WAV with the same format as the SD silence control.
    const bool diagnostic_format = !aiff && pcm.channels == 1 && pcm.bytes == 2 && pcm.rate == 44100;
    pcm.ram_silence = diagnostic_format && ram_silence_marker;
    pcm.batch_test = diagnostic_format && batch_marker && !pcm.ram_silence;
    if (aiff) {
        if (!declared || declared > pcm.total) return false;
        pcm.total = declared;
    }
    return pcm.total != 0;
}

static int32_t sample16(const uint8_t *p)
{
    if (pcm.bytes == 1) return (pcm.unsigned_8 ? (int)p[0] - 128 : (int8_t)p[0]) * 256;
    return (int16_t)integer(p + (pcm.big ? 0 : pcm.bytes - 2), 2, pcm.big);
}

static bool read_batched_bytes(uint8_t *out, uint32_t bytes)
{
    while (bytes) {
        if (pcm.input_used == pcm.input_valid) {
            const uint32_t count = pcm.source_remaining < BATCH_TEST_BYTES ?
                pcm.source_remaining : BATCH_TEST_BYTES;
            if (!count || denver_sd_read(pcm.file, pcm.input, count) != (int)count) return false;
            ++denver_pcm_batch_reads;
            pcm.input_used = 0;
            pcm.input_valid = count;
            pcm.source_remaining -= count;
        }
        const uint32_t available = pcm.input_valid - pcm.input_used;
        const uint32_t count = bytes < available ? bytes : available;
        memcpy(out, pcm.input + pcm.input_used, count);
        pcm.input_used += count;
        out += count;
        bytes -= count;
    }
    return true;
}

static bool read_pcm(int16_t *out, uint32_t frames)
{
    if (pcm.ram_silence) {
        memset(out, 0, frames * sizeof(*out));
        return true;
    }
    if (pcm.format == FLAC) return denver_flac_read(out, frames);
    if (pcm.format == ALAC) return denver_alac_read(out, frames);
    if (pcm.format == AAC) return denver_aac_read(out, frames);
    if (pcm.batch_test) return read_batched_bytes((uint8_t *)out, frames * 2);
    const unsigned stride = pcm.bytes * pcm.channels;
    if (stride == 2 && pcm.channels == 1 && !pcm.big)
        return denver_sd_read(pcm.file, out, frames * 2) == (int)(frames * 2);
    while (frames) {
        const unsigned capacity = INPUT_BYTES / stride;
        const unsigned count = frames < capacity ? frames : capacity;
        if (denver_sd_read(pcm.file, pcm.input, count * stride) != (int)(count * stride))
            return false;
        for (unsigned i = 0; i < count; ++i) {
            const uint8_t *p = pcm.input + i * stride;
            const int32_t left = sample16(p);
            *out++ = pcm.channels == 1 ? left : (left + sample16(p + pcm.bytes)) / 2;
        }
        frames -= count;
    }
    return true;
}

static void set_gain(uint8_t volume)
{
    ((void (*)(unsigned))(uintptr_t)DAC_GAIN)(denver_dac_gain(volume));
}

static void audio_irq(unsigned flags)
{
    // Stock dispatch reports whether DMA needs its next buffer or has stopped.
    if (flags & 2) {
        if (pcm.queued < pcm.filled) {
            const unsigned index = pcm.queued % pcm.slots;
            ((void (*)(void *, uint32_t))(uintptr_t)DAC_RELOAD)(
                pcm.buffers[index], pcm.sizes[index]);
            ++pcm.queued;
        } else if (pcm.cursor < pcm.total) {
            ++pcm.missed_reload;
        }
    } else if (flags & 4) {
        ((void (*)(void))(uintptr_t)DAC_STOP)();
        pcm.drained = true;
    }
}

static bool fill(void)
{
    const unsigned index = pcm.filled % pcm.slots;
    const uint32_t remaining = pcm.total - pcm.cursor;
    const uint32_t count = remaining < pcm.block_bytes / 2 ? remaining : pcm.block_bytes / 2;
    int16_t *out = (int16_t *)pcm.buffers[index];
    const uint32_t started = (pcm.format != PCM || (denver_debug_flags & DENVER_DEBUG_TRACE))
                                 ? denver_ticks() : 0;
    const bool ok = read_pcm(out, count);
    denver_audio_trace_refill(started);
    if (pcm.format != PCM) {
        const uint32_t elapsed = denver_ticks() - started;
        volatile uint32_t *maximum = pcm.format == FLAC ? &denver_flac_max_fill_ms :
                                     pcm.format == AAC ? &denver_aac_max_fill_ms :
                                                         &denver_alac_max_fill_ms;
        if (elapsed > *maximum) *maximum = elapsed;
    }
    if (!ok) return false;
    // Stock DMA works in two-sample units.
    if (count & 1) out[count] = 0;
    const uint32_t bytes = ((count + 1) & ~1u) * 2;
    ((void (*)(void *, uint32_t))(uintptr_t)DCACHE_SYNC)(out, bytes);
    pcm.sizes[index] = bytes;
    pcm.cursor += count;
    ++pcm.filled;
    return true;
}

static bool start_output(void)
{
    if (pcm.queued == pcm.filled) return false;
    const unsigned index = pcm.queued % pcm.slots;
    ++pcm.queued;
    pcm.drained = false;
    ((void (*)(unsigned))(uintptr_t)DAC_GAIN)(0);
    if (((int (*)(unsigned, void *, uint32_t))(uintptr_t)DAC_START)(
            pcm.rate, pcm.buffers[index], pcm.sizes[index]) != 0)
        return false;
    denver_dac_ramp(denver_dac_gain(pcm.volume));
    return true;
}

static void free_buffers(void)
{
    if (pcm.separate_buffers) {
        while (pcm.slots) denver_free(pcm.buffers[--pcm.slots]);
    } else if (pcm.slots) {
        denver_free(pcm.buffers[0]);
        pcm.slots = 0;
    }
}

static bool allocate_alac_buffers(unsigned bytes, unsigned minimum, unsigned wanted)
{
    pcm.separate_buffers = true;
    pcm.block_bytes = bytes;
    while (pcm.slots < wanted) {
        void *buffer = denver_alloc(bytes, 64);
        if (!buffer) break;
        pcm.buffers[pcm.slots++] = buffer;
    }
    if (pcm.slots >= minimum) return true;
    free_buffers();
    return false;
}

void denver_wav_stop(void)
{
    if (pcm.owns_output) {
        denver_dac_ramp(0);
        ((void (*)(void))(uintptr_t)DAC_STOP)();
        ((void (*)(uint32_t))(uintptr_t)DAC_CALLBACK)(pcm.previous_callback);
    }
    denver_spectrum_reset();
    if (pcm.file >= 0) denver_sd_close(pcm.file);
    free_buffers();
    if (pcm.input) denver_free(pcm.input);
    if (pcm.format == FLAC) denver_flac_unload();
    if (pcm.format == ALAC) denver_alac_unload();
    if (pcm.format == AAC) denver_aac_unload();
    pcm_missed[pcm.format] += pcm.missed_reload;
    memset(&pcm, 0, sizeof(pcm));
    pcm.file = -1;
}

uint32_t denver_pcm_missed_reloads(unsigned format)
{
    return format <= AAC ? pcm_missed[format] + (pcm.format == format ? pcm.missed_reload : 0) : 0;
}

static bool position(uint32_t ms)
{
    uint64_t frame = (uint64_t)ms * pcm.rate / 1000;
    if (frame >= pcm.total) frame = pcm.total - 1;
    pcm.cursor = (uint32_t)frame;
    if (pcm.format == FLAC) return denver_flac_seek(pcm.cursor);
    if (pcm.format == ALAC) return denver_alac_seek(pcm.cursor);
    if (pcm.format == AAC) return denver_aac_seek(pcm.cursor);
    if (pcm.ram_silence) return true;
    const uint32_t offset = pcm.offset + pcm.cursor * pcm.bytes * pcm.channels;
    pcm.input_used = pcm.input_valid = 0;
    if (pcm.batch_test) pcm.source_remaining = (pcm.total - pcm.cursor) * 2;
    return denver_sd_seek(pcm.file, (int32_t)offset) == (int32_t)offset;
}

static bool prime(void)
{
    pcm.filled = pcm.queued = 0;
    pcm.drained = false;
    while (pcm.filled < pcm.slots && pcm.cursor < pcm.total)
        if (!fill()) return false;
    return true;
}

static bool fail(unsigned reason)
{
    denver_audio_trace.pcm_start_failure = reason;
    denver_pcm_failures[pcm.format] = reason;
    denver_wav_stop();
    return false;
}

bool denver_wav_start(const char *path, uint32_t ms, uint8_t volume, uint32_t *duration, bool paused)
{
    denver_wav_stop();
    denver_audio_trace.pcm_start_failure = 0;
    denver_audio_trace.pcm_underruns = 0;
    if (suffix(path, ".flac") || suffix(path, ".fla")) pcm.format = FLAC;
    if (suffix(path, ".m4a") || suffix(path, ".alac") || suffix(path, ".ala")) pcm.format = ALAC;
    if (suffix(path, ".aac")) pcm.format = AAC;
    const int file = denver_sd_open(path);
    if (file < 0 || file > 3) return fail(PCM_OPEN);
    pcm.file = file;
    unsigned scratch = INPUT_BYTES;
    if (pcm.format == FLAC) {
        if (!denver_flac_open(file, &pcm.rate, &pcm.total)) return fail(PCM_HEADER);
        scratch = denver_flac_scratch_bytes();
    } else if (pcm.format == ALAC) {
        if (denver_alac_open(file, &pcm.rate, &pcm.total)) {
            scratch = denver_alac_scratch_bytes();
        } else if (suffix(path, ".m4a")) {
            denver_alac_unload();
            pcm.format = AAC;
            if (!denver_aac_open(file, &pcm.rate, &pcm.total)) return fail(PCM_HEADER);
            scratch = denver_aac_scratch_bytes();
        } else {
            return fail(PCM_HEADER);
        }
    } else if (pcm.format == AAC) {
        if (!denver_aac_open(file, &pcm.rate, &pcm.total)) return fail(PCM_HEADER);
        scratch = denver_aac_scratch_bytes();
    } else if (!pcm_header()) return fail(PCM_HEADER);
    if (!pcm.total || !supported_rate(pcm.rate)) return fail(PCM_HEADER);
    if (pcm.batch_test) scratch = BATCH_TEST_BYTES;
    // The ring and decoder scratch can occupy separate free regions.
    // Round scratch up to a 64-byte cache-line multiple so DMA reads never touch adjacent heap headers.
    pcm.input = denver_alloc((scratch + 63u) & ~63u, 64);
    if (!pcm.input) return fail(PCM_MEMORY);
    // A 4,096-frame ALAC packet can take longer to decode than a 2,048-frame
    // DMA block lasts. Prefer at least a packet's worth of total headroom.
    if (pcm.format == ALAC) {
        if (!allocate_alac_buffers(8192, 3, 4))
            allocate_alac_buffers(4096, 5, MAX_SLOTS);
    } else if (pcm.format == AAC) {
        // Prefer 6 / 5 / 4 contiguous 4,096 B (46.4 ms, 2 native AAC frames) slots
        // like FLAC (minimal allocator overhead), then fragmented 4,096 / 2,048 / 1,024 B.
        for (unsigned slots = MAX_SLOTS; !pcm.slots && slots >= MIN_SLOTS; --slots) {
            uint8_t *memory = denver_alloc(slots * MAX_BLOCK_BYTES, 64);
            if (!memory) continue;
            pcm.separate_buffers = false;
            pcm.block_bytes = MAX_BLOCK_BYTES;
            pcm.slots = slots;
            for (unsigned i = 0; i < slots; ++i) pcm.buffers[i] = memory + i * MAX_BLOCK_BYTES;
        }
        if (!pcm.slots &&
            !allocate_alac_buffers(4096, 4, 6) &&
            !allocate_alac_buffers(4096, 3, 6) &&
            !allocate_alac_buffers(2048, 4, 6)) {
            uint8_t *memory = denver_alloc(3 * MIN_BLOCK_BYTES, 64);
            if (memory) {
                pcm.separate_buffers = false;
                pcm.block_bytes = MIN_BLOCK_BYTES;
                pcm.slots = 3;
                for (unsigned i = 0; i < 3; ++i) pcm.buffers[i] = memory + i * MIN_BLOCK_BYTES;
            } else {
                allocate_alac_buffers(1024, 3, 6);
            }
        }
    }
    // At 48 kHz, an 8 KiB mono block gives the next SD refill about 85 ms.
    // Keep the smaller ring available when the stock heap is fragmented.
    const unsigned preferred_bytes = pcm.format == PCM ? PCM_BLOCK_BYTES : MAX_BLOCK_BYTES;
    for (unsigned bytes = preferred_bytes; !pcm.slots && bytes >= MIN_BLOCK_BYTES; bytes /= 2) {
        unsigned slots = pcm.format != ALAC && bytes <= MAX_BLOCK_BYTES ? MAX_SLOTS : MIN_SLOTS;
        uint8_t *memory = denver_alloc(slots * bytes, 64);
        if (!memory && slots != MIN_SLOTS) {
            slots = MIN_SLOTS;
            memory = denver_alloc(slots * bytes, 64);
        }
        if (!memory) continue;
        pcm.separate_buffers = false;
        pcm.block_bytes = bytes;
        pcm.slots = slots;
        for (unsigned i = 0; i < slots; ++i) pcm.buffers[i] = memory + i * bytes;
    }
    if (!pcm.slots) return fail(PCM_MEMORY);
    denver_audio_trace.pcm_buffer_bytes = pcm.block_bytes;
    if (pcm.format == FLAC) denver_flac_slots = pcm.slots;
    if (pcm.format == ALAC) {
        denver_alac_slots = pcm.slots;
        denver_alac_block_bytes = pcm.block_bytes;
    }
    if (pcm.format == AAC) {
        denver_aac_slots = pcm.slots;
        denver_aac_block_bytes = pcm.block_bytes;
    }
    if (pcm.format == FLAC) denver_flac_set_scratch(pcm.input);
    if (pcm.format == ALAC) denver_alac_set_scratch(pcm.input);
    if (pcm.format == AAC) denver_aac_set_scratch(pcm.input);
    pcm.volume = volume;
    pcm.paused = paused;
    if (!position(ms)) return fail(PCM_POSITION);
    if (!prime()) return fail(PCM_READ);
    pcm.previous_callback = *(volatile const uint32_t *)(uintptr_t)STOCK_CALLBACK;
    ((void (*)(void (*)(unsigned)))(uintptr_t)DAC_CALLBACK)(audio_irq);
    pcm.owns_output = true;
    if (!paused && !start_output()) return fail(PCM_OUTPUT);
    if (pcm.ram_silence) ++denver_pcm_ram_silence_runs;
    const uint64_t time = (uint64_t)pcm.total * 1000 / pcm.rate;
    *duration = time > UINT32_MAX ? UINT32_MAX : (uint32_t)time;
    return true;
}

bool denver_wav_seek(uint32_t ms, uint8_t volume)
{
    if (!pcm.owns_output) return false;
    denver_dac_ramp(0);
    ((void (*)(void))(uintptr_t)DAC_STOP)();
    pcm.volume = volume;
    return position(ms) && prime() && (pcm.paused || start_output());
}

bool denver_wav_set_paused(bool paused, uint8_t volume)
{
    if (!pcm.owns_output) return false;
    if (pcm.paused == paused) return true;
    pcm.paused = paused;
    pcm.volume = volume;
    if (paused) {
        denver_dac_ramp(0);
        ((void (*)(void))(uintptr_t)DAC_STOP)();
        // Replay up to 2 queued slots without rewinding past overwritten ring slots.
        uint32_t rewind = pcm.queued > 1 ? 2 : pcm.queued;
        const uint32_t buffered = pcm.filled - pcm.queued;
        const uint32_t spare = buffered < pcm.slots ? pcm.slots - buffered : 0;
        if (rewind > spare) rewind = spare;
        pcm.queued -= rewind;
        return true;
    }
    return start_output();
}

static bool service(unsigned limit)
{
    if (!pcm.owns_output) return false;
    if (pcm.paused) return true;
    denver_audio_trace.pcm_underruns = pcm.missed_reload;
    if (pcm.drained && pcm.cursor == pcm.total && pcm.queued == pcm.filled) {
        denver_wav_stop();
        return false;
    }
    // Keep the active and pending buffers owned by DMA until it drains.
    while (limit-- && pcm.cursor < pcm.total && pcm.filled - pcm.queued < (pcm.drained ? pcm.slots : pcm.slots - 2))
        if (!fill()) return fail(PCM_READ);
    if (pcm.drained && pcm.queued < pcm.filled &&
        (pcm.format == PCM || pcm.cursor == pcm.total || pcm.filled - pcm.queued >= pcm.slots - 1)) {
        if (!start_output()) return fail(PCM_OUTPUT);
    }
    return true;
}

uint32_t denver_wav_sample_rate(void) { return pcm.rate; }
bool denver_wav_service(void) { return service(4); }
bool denver_wav_service_during_draw(void) { return service(2); }
void denver_wav_set_volume(uint8_t volume)
{
    pcm.volume = volume;
    if (pcm.owns_output && !pcm.paused) set_gain(volume);
}

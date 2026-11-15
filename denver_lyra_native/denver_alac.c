#include "denver_alac.h"
#include "denver_sd.h"

#include <limits.h>
#include <string.h>

// Packet format and adaptive predictor follow the Apple Lossless reference:
// https://github.com/macosforge/alac
#define TAG(a,b,c,d) ((uint32_t)(a)<<24 | (uint32_t)(b)<<16 | (uint32_t)(c)<<8 | (d))
enum { ALAC_INPUT = 2048, SIZE_CACHE = 32 };

struct table { uint32_t offset, count; };
static struct {
    struct table sizes, chunks, layout, timing;
    uint32_t size, rate, total, frames, default_size;
    uint32_t packet, chunk, packets_left, offset, sizes_base;
    unsigned channels, history, history_mult, rice_limit, chunk_stride;
    uint32_t timescale;
    uint32_t packet_end, cursor, cache[SIZE_CACHE];
    unsigned input_pos, input_end, bit_count, out_pos, out_end;
    uint32_t pending;
    uint8_t *input;
    int16_t *samples;
    uint32_t *first_channel_high_bits;
    int file;
    bool error;
} alac;

static uint32_t big32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static bool read_at(uint32_t at, void *data, uint32_t size)
{
    if (at > alac.size || size > alac.size - at ||
        denver_sd_seek(alac.file, (int32_t)at) < 0 ||
        denver_sd_read(alac.file, data, size) != (int)size)
        return false;
    alac.cursor = at + size;
    return true;
}

struct box { uint32_t start, end, kind; };
static bool next_box(uint32_t at, uint32_t end, struct box *box)
{
    uint8_t header[16];
    if (at >= end || end - at < 8 || !read_at(at, header, 8)) return false;
    uint32_t length = big32(header);
    unsigned header_size = 8;
    if (length == 1) {
        if (end - at < 16 || !read_at(at + 8, header + 8, 8) || big32(header + 8))
            return false;
        length = big32(header + 12);
        header_size = 16;
    }
    if (!length) length = end - at;
    if (length < header_size || length > end - at) return false;
    *box = (struct box){at + header_size, at + length, big32(header + 4)};
    return true;
}

static bool read_table(struct box box, unsigned stride, struct table *table)
{
    uint8_t data[8];
    if (box.end - box.start < sizeof(data) || !read_at(box.start, data, sizeof(data)) || big32(data))
        return false;
    table->offset = box.start + sizeof(data);
    table->count = big32(data + 4);
    return table->count && table->count <= (box.end - table->offset) / stride;
}

static bool sample_description(struct box box)
{
    uint8_t data[28];
    struct box entry, config;
    if (box.end - box.start < 8 || !read_at(box.start, data, 8) ||
        big32(data) || big32(data + 4) != 1 ||
        !next_box(box.start + 8, box.end, &entry) || entry.kind != TAG('a','l','a','c') ||
        entry.end - entry.start < 28 || !read_at(entry.start, data, 28))
        return false;
    const unsigned version = data[8] * 256 + data[9];
    if (version > 1 || entry.end - entry.start < (version ? 44u : 28u)) return false;
    uint32_t at = entry.start + (version ? 44 : 28);
    while (next_box(at, entry.end, &config)) {
        if (config.kind == TAG('a','l','a','c')) {
            if (config.end - config.start < sizeof(data) || !read_at(config.start, data, sizeof(data)) ||
                big32(data) || data[8] || data[9] != 16 || !data[13] || data[13] > 2 ||
                !data[12] || data[12] > 15)
                return false;
            alac.frames = big32(data + 4);
            alac.history_mult = data[10];
            alac.history = data[11];
            alac.rice_limit = data[12];
            alac.channels = data[13];
            alac.rate = big32(data + 24);
            return alac.frames && alac.frames <= 4096;
        }
        at = config.end;
    }
    return false;
}

static bool sample_table(struct box table)
{
    uint8_t data[12];
    struct box box;
    bool described = false;
    for (uint32_t at = table.start; next_box(at, table.end, &box); at = box.end) {
        switch (box.kind) {
            case TAG('s','t','s','d'):
                described = sample_description(box);
                if (!described) return false;
                break;
            case TAG('s','t','s','z'):
                if (box.end - box.start < sizeof(data) || !read_at(box.start, data, sizeof(data)) || big32(data))
                    return false;
                alac.default_size = big32(data + 4);
                alac.sizes.count = big32(data + 8);
                alac.sizes.offset = box.start + sizeof(data);
                if (!alac.default_size && alac.sizes.count > (box.end - alac.sizes.offset) / 4)
                    return false;
                break;
            case TAG('s','t','t','s'):
                if (!read_table(box, 8, &alac.timing)) return false;
                break;
            case TAG('s','t','s','c'):
                if (!read_table(box, 12, &alac.layout)) return false;
                break;
            case TAG('s','t','c','o'): case TAG('c','o','6','4'):
                alac.chunk_stride = box.kind == TAG('s','t','c','o') ? 4 : 8;
                if (!read_table(box, alac.chunk_stride, &alac.chunks)) return false;
                break;
        }
    }
    if (!described || !alac.sizes.count || !alac.chunks.count || !alac.layout.count ||
        !alac.timing.count || alac.timing.count > 2 || alac.timescale != alac.rate)
        return false;
    uint32_t packets = 0, frames = 0;
    for (unsigned i = 0; i < alac.timing.count; ++i) {
        if (!read_at(alac.timing.offset + i * 8, data, 8)) return false;
        const uint32_t count = big32(data), samples = big32(data + 4);
        if (!count || count > alac.sizes.count - packets || !samples || samples > alac.frames ||
            (samples != alac.frames && (count != 1 || i + 1 != alac.timing.count)) ||
            count > ((uint32_t)INT32_MAX - frames) / samples)
            return false;
        packets += count;
        frames += count * samples;
    }
    alac.total = frames;
    return packets == alac.sizes.count && frames >= 2;
}

static bool track(struct box parent, unsigned level)
{
    static const uint32_t children[] = {TAG('m','d','i','a'), TAG('m','i','n','f'), TAG('s','t','b','l')};
    struct box box;
    for (uint32_t at = parent.start; next_box(at, parent.end, &box); at = box.end) {
        if (level == 1 && box.kind == TAG('m','d','h','d')) {
            uint8_t data[24];
            if (box.end - box.start < sizeof(data) || !read_at(box.start, data, sizeof(data)) || data[0] > 1)
                return false;
            alac.timescale = big32(data + (data[0] ? 20 : 12));
        } else if (box.kind == children[level]) {
            return level == 2 ? sample_table(box) : track(box, level + 1);
        }
    }
    return false;
}

bool denver_alac_open(int file, uint32_t *rate, uint32_t *frames)
{
    const int size = denver_sd_size(file);
    if (size < 32) return false;
    memset(&alac, 0, sizeof(alac));
    alac.file = file;
    alac.size = size;
    struct box box;
    for (uint32_t at = 0; next_box(at, alac.size, &box); at = box.end) {
        if (box.kind != TAG('m','o','o','v')) continue;
        struct box child;
        for (uint32_t pos = box.start; next_box(pos, box.end, &child); pos = child.end) {
            if (child.kind != TAG('t','r','a','k')) continue;
            alac.sizes = alac.chunks = alac.layout = alac.timing = (struct table){0};
            alac.timescale = 0;
            if (track(child, 0)) {
                *rate = alac.rate;
                *frames = alac.total;
                return true;
            }
        }
        break;
    }
    return false;
}

uint32_t denver_alac_scratch_bytes(void)
{
    return ALAC_INPUT + ((alac.frames + 1) & ~1u) * sizeof(int16_t) +
           (alac.channels == 2 ? ((alac.frames + 31) / 32) * sizeof(uint32_t) : 0);
}

void denver_alac_set_scratch(void *scratch)
{
    alac.input = scratch;
    alac.samples = (int16_t *)(alac.input + ALAC_INPUT);
    alac.first_channel_high_bits = (uint32_t *)(alac.samples + ((alac.frames + 1) & ~1u));
    alac.sizes_base = UINT32_MAX;
}

static uint32_t packet_size(uint32_t index)
{
    if (index >= alac.sizes.count) return 0;
    if (alac.default_size) return alac.default_size;
    const uint32_t base = index & ~(SIZE_CACHE - 1u);
    if (base != alac.sizes_base) {
        unsigned count = alac.sizes.count - base;
        if (count > SIZE_CACHE) count = SIZE_CACHE;
        if (!read_at(alac.sizes.offset + base * 4, alac.cache, count * 4)) return 0;
        alac.sizes_base = base;
    }
    return big32((const uint8_t *)&alac.cache[index - base]);
}

static bool locate(uint32_t packet)
{
    uint32_t begin = 1, first_packet = 0;
    uint8_t row[16];
    for (uint32_t i = 0; i < alac.layout.count; ++i) {
        const bool more = i + 1 < alac.layout.count;
        if (!read_at(alac.layout.offset + i * 12, row, more ? 16 : 12) || big32(row) != begin ||
            big32(row + 8) != 1)
            return false;
        const uint32_t per_chunk = big32(row + 4);
        const uint32_t end = more ? big32(row + 12) : alac.chunks.count + 1;
        if (!per_chunk || end <= begin || end > alac.chunks.count + 1 || per_chunk > alac.sizes.count)
            return false;
        const uint32_t chunk = (packet - first_packet) / per_chunk;
        if (chunk >= end - begin) {
            first_packet += (end - begin) * per_chunk;
            begin = end;
            continue;
        }
        const uint32_t skip = (packet - first_packet) % per_chunk;
        alac.chunk = begin + chunk;
        const uint32_t index = alac.chunk - 1;
        if (!read_at(alac.chunks.offset + index * alac.chunk_stride, row, alac.chunk_stride) ||
            (alac.chunk_stride == 8 && big32(row)))
            return false;
        alac.offset = big32(row + alac.chunk_stride - 4);
        alac.packets_left = per_chunk - skip;
        for (uint32_t n = packet - skip; n < packet; ++n) {
            const uint32_t size = packet_size(n);
            if (!size || alac.offset > alac.size || size > alac.size - alac.offset) return false;
            alac.offset += size;
        }
        return true;
    }
    return false;
}

static bool refill_input(void)
{
    uint32_t size = alac.packet_end - alac.cursor;
    if (size > ALAC_INPUT) size = ALAC_INPUT;
    if (!size) return false;
    if (denver_sd_read(alac.file, alac.input, size) != (int)size) {
        alac.error = true;
        return false;
    }
    alac.cursor += size;
    alac.input_pos = 0;
    alac.input_end = size;
    return true;
}

static inline bool ensure_bits(unsigned count)
{
    while (alac.bit_count < count) {
        if (alac.input_pos == alac.input_end && !refill_input()) return false;
        alac.pending = (alac.pending << 8) | alac.input[alac.input_pos++];
        alac.bit_count += 8;
    }
    return true;
}

static inline unsigned take_bits(unsigned count)
{
    alac.bit_count -= count;
    return (alac.pending >> alac.bit_count) & ((1u << count) - 1);
}

static unsigned get_bits(unsigned count)
{
    if (count == 32) {
        const unsigned high = get_bits(16);
        return (high << 16) | get_bits(16);
    }
    if (!ensure_bits(count)) {
        alac.error = true;
        return 0;
    }
    return take_bits(count);
}

static int32_t sign_extend(uint32_t value, unsigned depth)
{
    const uint32_t sign = 1u << (depth - 1);
    return (int32_t)(((value & (sign * 2 - 1)) ^ sign) - sign);
}

static unsigned log2_floor(unsigned n)
{
    unsigned bit = 0;
    if (n >= 1u << 16) { n >>= 16; bit += 16; }
    if (n >= 1u << 8) { n >>= 8; bit += 8; }
    if (n >= 1u << 4) { n >>= 4; bit += 4; }
    if (n >= 1u << 2) { n >>= 2; bit += 2; }
    return bit + (n >> 1);
}

static unsigned rice_value(unsigned k, unsigned raw, bool zero_run)
{
    // The unary prefix is at most nine bits. Peek once and consume it
    // without calling the bit reader separately for each leading one.
    const bool full = ensure_bits(9);
    const unsigned available = full ? 9 : alac.bit_count;
    const unsigned mask = (1u << available) - 1;
    const unsigned zeroes = ~(alac.pending >> (alac.bit_count - available)) & mask;
    if (!zeroes) {
        if (full) {
            alac.bit_count -= 9;
            return get_bits(raw);
        }
        alac.error = true;
        return 0;
    }
    const unsigned prefix = available - 1 - log2_floor(zeroes);
    alac.bit_count -= prefix + 1;
    if (k == 1 && !zero_run) return prefix;
    const unsigned base = (1u << k) - 1;
    if (!k) {
        alac.error = true;
        return 0;
    }
    const unsigned tail = get_bits(k - 1);
    return prefix * (zero_run ? base & ((1u << alac.rice_limit) - 1) : base) +
        (tail ? (tail << 1) + get_bits(1) - 1 : 0);
}

struct predictor { int16_t coefficients[31]; unsigned order, shift, multiplier, mode; };

static void read_predictor(struct predictor *p)
{
    p->mode = get_bits(4);
    p->shift = get_bits(4);
    p->multiplier = get_bits(3) * alac.history_mult / 4;
    p->order = get_bits(5);
    for (unsigned i = 0; i < p->order; ++i) p->coefficients[i] = (int16_t)get_bits(16);
}

static bool channel(struct predictor *p, unsigned count, unsigned depth, unsigned mix_shift,
                    int mix, bool second)
{
    if ((p->mode != 0 && p->mode != 15) || (p->order && p->order != 31 && !p->shift))
        return false;
    unsigned mean = alac.history, zeroes = 0, bias = 0;
    int32_t history[64], previous = 0, integrated = 0;
    for (unsigned i = 0; i < count; ++i) {
        int32_t residual = 0;
        if (zeroes) {
            --zeroes;
        } else {
            unsigned k = log2_floor((mean >> 9) + 3);
            if (k > alac.rice_limit) k = alac.rice_limit;
            const unsigned raw = rice_value(k, depth, false);
            const unsigned folded = raw + bias;
            if (raw > (1u << depth)) return false;
            residual = (int32_t)((folded >> 1) ^ (0u - (folded & 1)));
            mean = raw > 65535 ? 65535 : p->multiplier * folded + mean - ((p->multiplier * mean) >> 9);
            bias = 0;
            if (mean < 128 && i + 1 < count) {
                k = 7 - log2_floor(mean ? mean : 1) + ((mean + 16) >> 6) + !mean;
                zeroes = rice_value(k, 16, true);
                if (zeroes > count - i - 1) return false;
                bias = zeroes < 65535;
                mean = 0;
            }
        }
        if (alac.error) return false;
        if (p->mode) residual = integrated = sign_extend((uint32_t)integrated + residual, depth);
        int32_t value = residual;
        if (p->order) {
            if (i <= p->order || p->order == 31) {
                value = sign_extend((uint32_t)previous + residual, depth);
            } else {
                const int32_t *recent = history + (i & 31) + 31;
                const int32_t base = recent[-(int)p->order];
                uint32_t sum = 1u << (p->shift - 1);
                for (unsigned j = 0; j < p->order; ++j)
                    sum += (uint32_t)p->coefficients[j] * (uint32_t)(recent[-(int)j] - base);
                value = sign_extend((uint32_t)residual + base + ((int32_t)sum >> p->shift), depth);
                // A 17-bit residual and a 31-tap correction fit in int32_t.
                // Each step moves the error toward zero and exits on crossing.
                int32_t error = residual;
                for (unsigned j = p->order; error && j; --j) {
                    const int32_t delta = base - recent[1 - (int)j];
                    const int sign = (delta > 0) - (delta < 0);
                    const bool positive = residual > 0;
                    p->coefficients[j - 1] += positive ? -sign : sign;
                    const int32_t direction = positive ? sign : -sign;
                    error -= (int32_t)(p->order - j + 1) * ((direction * delta) >> p->shift);
                    if (positive ? error <= 0 : error >= 0) break;
                }
            }
        }
        previous = value;
        history[i & 31] = history[(i & 31) + 32] = value;
        if (second) {
            int32_t first = alac.samples[i];
            if (mix) {
                const unsigned low_sign = (uint16_t)first >> 15;
                const unsigned high_bit = (alac.first_channel_high_bits[i / 32] >> (i % 32)) & 1;
                first += ((int)low_sign - (int)high_bit) * 65536;
                const int32_t right = first - ((mix * value) >> mix_shift);
                value = ((int16_t)right + (int16_t)(right + value)) / 2;
            } else {
                value = ((int16_t)first + (int16_t)value) / 2;
            }
        } else if (mix && depth == 17) {
            // Preserve the 17th predictor bit for stereo decorrelation.
            const uint32_t bit = 1u << (i % 32);
            uint32_t *high_bits = &alac.first_channel_high_bits[i / 32];
            if (value < 0) *high_bits |= bit;
        }
        alac.samples[i] = (int16_t)value;
    }
    return true;
}

static bool decode_packet(void)
{
    if (!alac.packets_left && !locate(alac.packet)) return false;
    const uint32_t size = packet_size(alac.packet);
    if (!size || alac.offset > alac.size || size > alac.size - alac.offset ||
        (alac.cursor != alac.offset && denver_sd_seek(alac.file, (int32_t)alac.offset) < 0))
        return false;
    alac.cursor = alac.offset;
    alac.packet_end = alac.offset + size;
    alac.input_pos = alac.input_end = alac.bit_count = 0;
    alac.error = false;
    if (get_bits(3) != alac.channels - 1 || get_bits(16) & 4095) return false;
    const unsigned flags = get_bits(4);
    if (flags & 6) return false;
    const uint32_t frames = flags & 8 ? get_bits(32) : alac.frames;
    const uint32_t start = alac.packet * alac.frames;
    if (start >= alac.total || !frames || frames > alac.frames ||
        frames != (alac.total - start < alac.frames ? alac.total - start : alac.frames))
        return false;
    if (flags & 1) {
        for (uint32_t i = 0; i < frames; ++i) {
            int32_t sample = (int16_t)get_bits(16);
            if (alac.channels == 2) sample = (sample + (int16_t)get_bits(16)) / 2;
            alac.samples[i] = sample;
        }
    } else {
        const unsigned shift = get_bits(8);
        const int mix = (int8_t)get_bits(8);
        if (shift > 31 || (alac.channels == 1 && mix)) return false;
        struct predictor predictors[2];
        for (unsigned i = 0; i < alac.channels; ++i) read_predictor(&predictors[i]);
        if (mix) memset(alac.first_channel_high_bits, 0, ((frames + 31) / 32) * sizeof(uint32_t));
        for (unsigned i = 0; i < alac.channels; ++i)
            if (!channel(&predictors[i], frames, 15 + alac.channels, shift, mix, i != 0))
                return false;
    }
    if (alac.error || get_bits(3) != 7 || alac.error) return false;
    alac.offset = alac.packet_end;
    ++alac.packet;
    --alac.packets_left;
    alac.out_pos = 0;
    alac.out_end = frames;
    return true;
}

bool denver_alac_seek(uint32_t frame)
{
    if (frame >= alac.total) return false;
    alac.packet = frame / alac.frames;
    alac.packets_left = alac.out_pos = alac.out_end = 0;
    if (frame % alac.frames) {
        if (!decode_packet()) return false;
        alac.out_pos = frame % alac.frames;
    }
    return true;
}

bool denver_alac_read(int16_t *output, uint32_t count)
{
    while (count) {
        if (alac.out_pos == alac.out_end && !decode_packet()) return false;
        const uint32_t available = alac.out_end - alac.out_pos;
        const uint32_t take = count < available ? count : available;
        memcpy(output, alac.samples + alac.out_pos, take * sizeof(*output));
        output += take;
        alac.out_pos += take;
        count -= take;
    }
    return true;
}

const struct denver_alac_api *denver_alac_module(void)
{
    static const struct denver_alac_api api = {
        denver_alac_open, denver_alac_scratch_bytes, denver_alac_set_scratch,
        denver_alac_seek, denver_alac_read
    };
    return &api;
}

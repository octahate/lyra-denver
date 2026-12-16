#include "denver_flac.h"
#include "denver_sd.h"

#include <limits.h>
#include <string.h>

// Native FLAC framing and residual coding, RFC 9639 sections 8–9.
// 8 KiB SD read batching cuts SD-rail burst cadence by 4x on Denver hardware.
enum { INPUT_BYTES = 8192, MAX_BLOCK = 4608 };
static struct {
    int file;
    uint32_t size, first, end, rate, total, next_sample;
    unsigned channels, depth, max_block;
    unsigned pos, count, crc_start, bits, pending, output_pos, output_end;
    uint16_t crc;
    bool failed, checksum;
    uint8_t *input;
    int32_t *samples;
} flac;

static unsigned be16(const uint8_t *p)
{
    return (unsigned)p[0] << 8 | p[1];
}

bool denver_flac_open(int file, uint32_t *rate, uint32_t *frames)
{
    uint8_t info[38];
    const int size = denver_sd_size(file);
    if (size < 42 || denver_sd_seek(file, 0) < 0 ||
        denver_sd_read(file, info, 4) != 4 || memcmp(info, "fLaC", 4) ||
        denver_sd_read(file, info, sizeof(info)) != sizeof(info) ||
        (info[0] & 127u) != 0 || info[1] || be16(info + 2) != 34)
        return false;
    const unsigned max_block = be16(info + 6);
    const unsigned channels = ((info[16] >> 1) & 7) + 1;
    const unsigned depth = ((info[16] & 1) << 4 | info[17] >> 4) + 1;
    const uint32_t sample_rate = (uint32_t)be16(info + 14) << 4 | info[16] >> 4;
    const uint32_t total = (uint32_t)be16(info + 18) << 16 | be16(info + 20);
    if (!sample_rate || max_block < 16 || max_block > MAX_BLOCK || channels > 2 || depth > 24 ||
        (info[17] & 15) || total == 1 || total > INT32_MAX)
        return false;
    uint32_t offset = 42;
    while (!(info[0] & 128u)) {
        if (offset > (uint32_t)size - 4 ||
            denver_sd_seek(file, (int32_t)offset) < 0 || denver_sd_read(file, info, 4) != 4)
            return false;
        const uint32_t length = (uint32_t)info[1] << 16 | be16(info + 2);
        offset += 4;
        if (length > (uint32_t)size - offset) return false;
        offset += length;
    }
    if (offset >= (uint32_t)size) return false;
    flac.file = file;
    flac.first = offset;
    flac.size = size;
    flac.max_block = max_block;
    flac.channels = channels;
    flac.depth = depth;
    flac.rate = *rate = sample_rate;
    flac.total = *frames = total;
    return true;
}

uint32_t denver_flac_scratch_bytes(void)
{
    return INPUT_BYTES + flac.max_block * sizeof(int32_t);
}

void denver_flac_set_scratch(void *scratch)
{
    flac.input = scratch;
    flac.samples = (int32_t *)(flac.input + INPUT_BYTES);
    flac.pos = flac.count = flac.end = 0;
}

static bool jump(uint32_t address)
{
    flac.bits = flac.pending = 0;
    flac.failed = false;
    if (address >= flac.end - flac.count && address < flac.end) {
        flac.pos = address - (flac.end - flac.count);
        return true;
    }
    flac.pos = flac.count = 0;
    flac.end = address;
    return denver_sd_seek(flac.file, (int32_t)address) >= 0;
}

// Check each consumed byte once, in contiguous runs at refill and frame end.
static void crc_consumed(void)
{
    static const uint16_t table[256] = {
        0x0000, 0x8005, 0x800f, 0x000a, 0x801b, 0x001e, 0x0014, 0x8011,
        0x8033, 0x0036, 0x003c, 0x8039, 0x0028, 0x802d, 0x8027, 0x0022,
        0x8063, 0x0066, 0x006c, 0x8069, 0x0078, 0x807d, 0x8077, 0x0072,
        0x0050, 0x8055, 0x805f, 0x005a, 0x804b, 0x004e, 0x0044, 0x8041,
        0x80c3, 0x00c6, 0x00cc, 0x80c9, 0x00d8, 0x80dd, 0x80d7, 0x00d2,
        0x00f0, 0x80f5, 0x80ff, 0x00fa, 0x80eb, 0x00ee, 0x00e4, 0x80e1,
        0x00a0, 0x80a5, 0x80af, 0x00aa, 0x80bb, 0x00be, 0x00b4, 0x80b1,
        0x8093, 0x0096, 0x009c, 0x8099, 0x0088, 0x808d, 0x8087, 0x0082,
        0x8183, 0x0186, 0x018c, 0x8189, 0x0198, 0x819d, 0x8197, 0x0192,
        0x01b0, 0x81b5, 0x81bf, 0x01ba, 0x81ab, 0x01ae, 0x01a4, 0x81a1,
        0x01e0, 0x81e5, 0x81ef, 0x01ea, 0x81fb, 0x01fe, 0x01f4, 0x81f1,
        0x81d3, 0x01d6, 0x01dc, 0x81d9, 0x01c8, 0x81cd, 0x81c7, 0x01c2,
        0x0140, 0x8145, 0x814f, 0x014a, 0x815b, 0x015e, 0x0154, 0x8151,
        0x8173, 0x0176, 0x017c, 0x8179, 0x0168, 0x816d, 0x8167, 0x0162,
        0x8123, 0x0126, 0x012c, 0x8129, 0x0138, 0x813d, 0x8137, 0x0132,
        0x0110, 0x8115, 0x811f, 0x011a, 0x810b, 0x010e, 0x0104, 0x8101,
        0x8303, 0x0306, 0x030c, 0x8309, 0x0318, 0x831d, 0x8317, 0x0312,
        0x0330, 0x8335, 0x833f, 0x033a, 0x832b, 0x032e, 0x0324, 0x8321,
        0x0360, 0x8365, 0x836f, 0x036a, 0x837b, 0x037e, 0x0374, 0x8371,
        0x8353, 0x0356, 0x035c, 0x8359, 0x0348, 0x834d, 0x8347, 0x0342,
        0x03c0, 0x83c5, 0x83cf, 0x03ca, 0x83db, 0x03de, 0x03d4, 0x83d1,
        0x83f3, 0x03f6, 0x03fc, 0x83f9, 0x03e8, 0x83ed, 0x83e7, 0x03e2,
        0x83a3, 0x03a6, 0x03ac, 0x83a9, 0x03b8, 0x83bd, 0x83b7, 0x03b2,
        0x0390, 0x8395, 0x839f, 0x039a, 0x838b, 0x038e, 0x0384, 0x8381,
        0x0280, 0x8285, 0x828f, 0x028a, 0x829b, 0x029e, 0x0294, 0x8291,
        0x82b3, 0x02b6, 0x02bc, 0x82b9, 0x02a8, 0x82ad, 0x82a7, 0x02a2,
        0x82e3, 0x02e6, 0x02ec, 0x82e9, 0x02f8, 0x82fd, 0x82f7, 0x02f2,
        0x02d0, 0x82d5, 0x82df, 0x02da, 0x82cb, 0x02ce, 0x02c4, 0x82c1,
        0x8243, 0x0246, 0x024c, 0x8249, 0x0258, 0x825d, 0x8257, 0x0252,
        0x0270, 0x8275, 0x827f, 0x027a, 0x826b, 0x026e, 0x0264, 0x8261,
        0x0220, 0x8225, 0x822f, 0x022a, 0x823b, 0x023e, 0x0234, 0x8231,
        0x8213, 0x0216, 0x021c, 0x8219, 0x0208, 0x820d, 0x8207, 0x0202,
    };
    unsigned crc = flac.crc;
    for (unsigned i = flac.crc_start; i < flac.pos; ++i)
        crc = ((crc << 8) & 0xffffu) ^ table[(crc >> 8) ^ flac.input[i]];
    flac.crc = (uint16_t)crc;
}

static bool refill(void)
{
    if (flac.checksum) crc_consumed();
    const int got = denver_sd_read(flac.file, flac.input, INPUT_BYTES);
    if (got <= 0 || got > INPUT_BYTES) {
        flac.failed = true;
        return false;
    }
    flac.count = got;
    flac.end += got;
    flac.pos = flac.crc_start = 0;
    return true;
}

static inline unsigned byte(void)
{
    if (flac.failed || (flac.pos == flac.count && !refill())) return 0;
    return flac.input[flac.pos++];
}

static unsigned bits(unsigned count)
{
    unsigned value = 0;
    while (count) {
        if (!flac.bits) {
            flac.pending = byte();
            flac.bits = 8;
        }
        const unsigned take = count < flac.bits ? count : flac.bits;
        flac.bits -= take;
        count -= take;
        value = (value << take) | ((flac.pending >> flac.bits) & ((1u << take) - 1));
    }
    return value;
}

static int32_t signed_bits(unsigned count)
{
    if (!count) return 0;
    const unsigned sign = 1u << (count - 1);
    return (int32_t)((bits(count) ^ sign) - sign);
}

static unsigned unary(void)
{
    unsigned count = 0;
    for (;;) {
        if (!flac.bits) {
            flac.pending = byte();
            flac.bits = 8;
        }
        if (flac.failed || count > 65536) {
            flac.failed = true;
            return 0;
        }
        const unsigned value = flac.pending & ((1u << flac.bits) - 1);
        if (!value) {
            count += flac.bits;
            flac.bits = 0;
        } else {
            unsigned mask = 1u << (flac.bits - 1);
            while (!(value & mask)) {
                mask >>= 1;
                --flac.bits;
                ++count;
            }
            --flac.bits;
            return count;
        }
    }
}

static unsigned header_byte(unsigned *crc)
{
    const unsigned value = byte();
    *crc ^= value;
    for (unsigned i = 0; i < 8; ++i)
        *crc = ((*crc << 1) ^ (*crc & 128 ? 7u : 0u)) & 255;
    return value;
}

struct frame_header {
    uint32_t sample;
    unsigned count, assignment;
};

static bool frame_header(struct frame_header *frame)
{
    unsigned crc = 0;
    if (header_byte(&crc) != 0xff) return false;
    const unsigned sync = header_byte(&crc);
    if ((sync & 0xfe) != 0xf8) return false;
    const unsigned format = header_byte(&crc);
    const unsigned channels = header_byte(&crc);
    const unsigned block = format >> 4, rate_code = format & 15;
    const unsigned assignment = channels >> 4, depth_code = (channels >> 1) & 7;
    static const uint8_t depths[] = {0, 8, 12, 0, 16, 20, 24, 32};
    if (!block || rate_code == 15 || (channels & 1) || depth_code == 3 ||
        (depth_code && depths[depth_code] != flac.depth) ||
        (flac.channels == 1 ? assignment != 0 : assignment != 1 && (assignment < 8 || assignment > 10)))
        return false;

    uint32_t number = header_byte(&crc);
    if (number & 128) {
        unsigned prefix = 128, count = 0;
        while (number & prefix) { ++count; prefix >>= 1; }
        if (count < 2 || count > 7) return false;
        number &= prefix - 1;
        for (unsigned i = 1; i < count; ++i) {
            const unsigned digit = header_byte(&crc);
            if ((digit & 0xc0) != 0x80 || number > (UINT32_MAX >> 6)) return false;
            number = (number << 6) | (digit & 63);
        }
    }
    unsigned count;
    if (block == 6 || block == 7) {
        count = header_byte(&crc);
        if (block == 7) count = (count << 8) | header_byte(&crc);
        ++count;
    } else {
        count = block == 1 ? 192 : block <= 5 ? 144u << block : 1u << block;
    }
    static const uint32_t rates[] = {
        0, 88200, 176400, 192000, 8000, 16000, 22050, 24000, 32000, 44100, 48000, 96000
    };
    unsigned rate = flac.rate;
    if (rate_code >= 12) {
        rate = header_byte(&crc);
        if (rate_code == 12) rate *= 1000;
        else {
            rate = (rate << 8) | header_byte(&crc);
            if (rate_code == 14) rate *= 10;
        }
    } else if (rate_code) rate = rates[rate_code];
    if (crc != byte() || flac.failed || count > flac.max_block || rate != flac.rate)
        return false;
    if (!(sync & 1)) {
        if (flac.total && number > flac.total / flac.max_block) return false;
        number *= flac.max_block;
    }
    if (flac.total && (number >= flac.total || count > flac.total - number)) return false;
    *frame = (struct frame_header){number, count, assignment};
    return true;
}

static bool subframe(unsigned count, unsigned depth, unsigned assignment, bool mix)
{
    static const int8_t fixed[5][4] = {{0}, {1}, {2,-1}, {3,-3,1}, {4,-6,4,-1}};
    int32_t history[64], coeff[32];
    const unsigned flags = bits(8);
    if (flags & 128) return false;
    const unsigned type = flags >> 1;
    const unsigned wasted = (flags & 1) ? unary() + 1 : 0;
    if (wasted >= depth || flac.failed) return false;
    depth -= wasted;
    const unsigned order = type >= 32 ? type - 31 : type >= 8 && type <= 12 ? type - 8 : 0;
    if (order >= count || (type > 1 && (type < 8 || (type > 12 && type < 32))))
        return false;
    const int32_t limit = 1 << (depth - 1);
    int32_t sample = type == 0 ? signed_bits(depth) : 0;
    unsigned partition_size = count, partition_end = 0, parameter_bits = 0, rice = 0, raw = 0;
    unsigned partitions = 1, current_partition = 0;
    bool wide = false;
    int shift = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (type == 1 || i < order) {
            sample = signed_bits(depth);
        } else if (type >= 8) {
            if (i == order) {
                if (type >= 32) {
                    const unsigned precision = bits(4) + 1;
                    shift = signed_bits(5);
                    if (precision == 16 || shift < 0) return false;
                    for (unsigned j = 0; j < order; ++j) coeff[j] = signed_bits(precision);
                } else {
                    for (unsigned j = 0; j < order; ++j) coeff[j] = fixed[order][j];
                }
                unsigned magnitude = 0;
                for (unsigned j = 0; j < order; ++j)
                    magnitude += coeff[j] < 0 ? -coeff[j] : coeff[j];
                wide = magnitude > ((unsigned)INT32_MAX >> (depth - 1));
                const unsigned method = bits(2);
                partitions = 1u << bits(4);
                partition_size = count / partitions;
                if (method > 1 || count % partitions || partition_size <= order) return false;
                parameter_bits = 4 + method;
                current_partition = 0;
                partition_end = (partitions == 1) ? count : partition_size;
            }
            const unsigned escape = (1u << parameter_bits) - 1;
            if (i == order) {
                rice = bits(parameter_bits);
                if (rice == escape) raw = bits(5);
            } else if (i == partition_end && i < count) {
                ++current_partition;
                partition_end = (current_partition == partitions - 1) ? count : (current_partition + 1) * partition_size;
                rice = bits(parameter_bits);
                if (rice == escape) raw = bits(5);
            }
            int32_t residual;
            if (rice == escape) residual = signed_bits(raw);
            else {
                const unsigned quotient = unary();
                if (quotient > (UINT32_MAX >> rice)) return false;
                const unsigned encoded = (quotient << rice) | bits(rice);
                residual = (int32_t)((encoded >> 1) ^ (0u - (encoded & 1)));
            }
            const int32_t *past = history + (i & 31) + 32;
            if (wide) {
                // A 12-bit low digit times a signed 15-bit coefficient
                // can be summed 32 times without overflowing int32_t.
                // Split the sample to avoid a software 64-bit multiply per tap.
                int64_t high = 0;
                int32_t low = 0;
                for (unsigned j = 0; j < order; ++j) {
                    const int32_t previous = past[-1 - (int)j];
                    high += (previous >> 12) * coeff[j];
                    low += (previous & 4095) * coeff[j];
                }
                const int64_t value = ((high * 4096 + low) >> shift) + residual;
                if (value < -limit || value >= limit) return false;
                sample = (int32_t)value;
            } else {
                int32_t narrow = 0;
                for (unsigned j = 0; j < order; ++j) narrow += past[-1 - (int)j] * coeff[j];
                int32_t value;
                if (__builtin_add_overflow(narrow >> shift, residual, &value) ||
                    value < -limit || value >= limit) return false;
                sample = value;
            }
        }
        if (flac.failed) return false;
        history[i & 31] = history[(i & 31) + 32] = sample;
        int32_t value = sample * (int32_t)(1u << wasted);
        if (mix) {
            const int32_t first = flac.samples[i];
            switch (assignment) {
                case 8: value = (first * 2 - value) / 2; break;
                case 9: value = (value * 2 + first) / 2; break;
                case 10: value = (first * 2 + (value & 1)) / 2; break;
                default: value = (first + value) / 2; break;
            }
            const int32_t bound = 1 << (flac.depth - 1);
            if (value < -bound || value >= bound) return false;
        }
        flac.samples[i] = (int32_t)value;
    }
    return true;
}

static bool decode(void)
{
    flac.crc = 0;
    flac.crc_start = flac.pos;
    flac.checksum = true;
    struct frame_header frame;
    if (!frame_header(&frame) || frame.sample != flac.next_sample ||
        !subframe(frame.count, flac.depth + (frame.assignment == 9), frame.assignment, false) ||
        (flac.channels == 2 && !subframe(frame.count,
            flac.depth + (frame.assignment == 8 || frame.assignment == 10), frame.assignment, true)) ||
        bits(flac.bits))
        return false;
    crc_consumed();
    flac.checksum = false;
    const unsigned high = byte();
    if (flac.crc != ((high << 8) | byte()) || flac.failed) return false;
    flac.output_pos = 0;
    flac.output_end = frame.count;
    flac.next_sample += frame.count;
    return true;
}

bool denver_flac_seek(uint32_t wanted)
{
    flac.output_pos = flac.output_end = 0;
    flac.checksum = false;
    flac.next_sample = 0;
    if (!wanted) return jump(flac.first);
    if (flac.total && wanted >= flac.total) return false;
    // Search byte-aligned frame headers, using the frame's sample number and
    // CRC-8 to avoid decoding every earlier frame in the file.
    uint32_t low = flac.first, high = flac.size;
    for (unsigned probe = 0; low < high && probe < 32; ++probe) {
        const bool linear = high - low <= 32768;
        const uint32_t start = linear ? low : low + (high - low) / 2;
        uint32_t at = start;
        if (!jump(at)) return false;
        for (; at < high && at - start < 32768; ++at) {
            if (byte() != 0xff) {
                if (flac.failed) return false;
                continue;
            }
            struct frame_header frame;
            if (!jump(at)) return false;
            if (frame_header(&frame)) {
                if (wanted >= frame.sample && wanted - frame.sample < frame.count) {
                    flac.next_sample = frame.sample;
                    if (!jump(at) || !decode()) return false;
                    flac.output_pos = wanted - frame.sample;
                    return true;
                }
                if (frame.sample > wanted) {
                    high = at;
                    break;
                }
                low = at + 1;
                if (!linear) break;
                if (!jump(at + 1)) return false;
                continue;
            }
            if (!jump(at + 1)) return false;
        }
        if (at >= high || at - start == 32768) {
            if (linear) return false;
            high = start;
        }
    }
    return false;
}

bool denver_flac_read(int16_t *output, uint32_t count)
{
    while (count) {
        if (flac.output_pos == flac.output_end && !decode()) return false;
        unsigned available = flac.output_end - flac.output_pos;
        if (available > count) available = count;
        const int shift = (int)flac.depth - 16;
        for (unsigned i = 0; i < available; ++i) {
            const int32_t sample = flac.samples[flac.output_pos++];
            *output++ = (int16_t)(shift < 0 ? sample * (1 << -shift) : sample >> shift);
        }
        count -= available;
    }
    return true;
}

const struct denver_flac_api *denver_flac_module(void)
{
    static const struct denver_flac_api api = {
        denver_flac_open, denver_flac_scratch_bytes, denver_flac_set_scratch,
        denver_flac_seek, denver_flac_read
    };
    return &api;
}

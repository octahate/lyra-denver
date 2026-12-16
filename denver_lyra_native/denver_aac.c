#include "denver_aac.h"
#include "denver_sd.h"
#include "helix_aac/aacdec.h"
#include "helix_aac/coder.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    SD_BUF_BYTES = 4096,
    INBUF_BYTES = 5120,
    INBUF_PADDED = (INBUF_BYTES + 63) & ~63u,
    DECODER_BYTES = ((sizeof(AACDecInfo) + 63) & ~63u) + ((sizeof(PSInfoBase) + 63) & ~63u),
    PCM_OUT_SAMPLES = AAC_MAX_NSAMPS * AAC_MAX_NCHANS,
};

struct aac_scratch {
    /* Dedicated 64-byte-aligned read-only-from-CPU SD DMA buffer at offset 0.
     * Stock SD_READ invalidates 64-byte D-cache lines; keeping sd_buf isolated
     * guarantees DMA never wipes dirty memmove() bytes in inbuf or decoder_mem. */
    uint8_t sd_buf[SD_BUF_BYTES];
    uint8_t inbuf[INBUF_PADDED];
    uint8_t decoder_mem[DECODER_BYTES];
    int16_t pcm_out[PCM_OUT_SAMPLES];
};

struct mp4_state {
    bool active;
    uint32_t sample_count;
    uint32_t sample_index;
    uint32_t stsz_offset;
    uint32_t stsz_fixed;
    uint32_t stco_offset;
    uint32_t stco_count;
    bool stco_64;
    uint32_t stsc_offset;
    uint32_t stsc_count;
    uint32_t cur_stsc;
    uint32_t cur_chunk;
    uint32_t cur_chunk_first_sample;
    uint32_t cur_chunk_samples;
    uint32_t cur_sample_in_chunk;
    uint32_t cur_file_offset;
};

static struct {
    int file;
    uint32_t file_size;
    uint32_t data_start;
    uint32_t file_pos;
    uint32_t rate;
    uint32_t channels;
    uint32_t total_frames;
    uint32_t in_len;
    uint32_t in_pos;
    uint32_t pcm_len;
    uint32_t pcm_pos;
    struct aac_scratch *scratch;
    HAACDecoder dec;
    struct mp4_state mp4;
} aac;

static uint32_t muldiv64_32(uint64_t num, uint32_t den)
{
    if (!den) return 0;
    uint32_t q = 0;
    uint64_t rem = 0;
    for (int i = 63; i >= 0; --i) {
        rem = (rem << 1) | ((num >> i) & 1u);
        if (rem >= den) {
            rem -= den;
            if (i < 32) q |= (1u << i);
        }
    }
    return q;
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static bool read_at(uint32_t offset, void *buf, uint32_t len)
{
    if (offset > aac.file_size || len > aac.file_size - offset) return false;
    if (denver_sd_seek(aac.file, (int32_t)offset) != (int32_t)offset) return false;
    if ((((uintptr_t)buf & 63u) == 0) && (len >= 64u))
        return denver_sd_read(aac.file, buf, len) == (int)len;
    _Alignas(64) uint8_t tmp[512];
    uint8_t *dst = (uint8_t *)buf;
    while (len > 0) {
        const uint32_t chunk = len > sizeof(tmp) ? sizeof(tmp) : len;
        if (denver_sd_read(aac.file, tmp, chunk) != (int)chunk) return false;
        memcpy(dst, tmp, chunk);
        dst += chunk;
        len -= chunk;
    }
    return true;
}

static bool parse_adts_header(const uint8_t *h, uint32_t *rate, uint32_t *ch, uint32_t *frame_len)
{
    static const uint32_t kRates[12] = {
        96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000
    };
    if (h[0] != 0xFF || (h[1] & 0xF6) != 0xF0) return false;
    const unsigned profile = (h[2] >> 6) & 3u;
    const unsigned sfi = (h[2] >> 2) & 0x0Fu;
    const unsigned channels = ((h[2] & 1u) << 2) | (h[3] >> 6);
    const unsigned flen = (((unsigned)(h[3] & 3u)) << 11) | ((unsigned)h[4] << 3) | (h[5] >> 5);
    if (profile != 1 || sfi >= 12 || channels < 1 || channels > 2 || flen < 7 || flen > INBUF_BYTES)
        return false;
    *rate = kRates[sfi];
    *ch = channels;
    *frame_len = flen;
    return true;
}

/* ---- Minimal MP4 / M4A (mp4a AAC-LC) atom parser ---- */
static bool mp4_find_child(uint32_t start, uint32_t end, const char tag[4],
                           uint32_t *c_start, uint32_t *c_end)
{
    uint32_t at = start;
    uint8_t hdr[16];
    while (at + 8 <= end) {
        if (!read_at(at, hdr, 8)) return false;
        uint32_t size = be32(hdr);
        uint32_t hdr_len = 8;
        if (size == 1) {
            if (at + 16 > end || !read_at(at + 8, hdr + 8, 8)) return false;
            if (be32(hdr + 8) != 0) return false;
            size = be32(hdr + 12);
            hdr_len = 16;
        } else if (size == 0) {
            size = end - at;
        }
        if (size < hdr_len || size > end - at) return false;
        if (!memcmp(hdr + 4, tag, 4)) {
            *c_start = at + hdr_len;
            *c_end = at + size;
            return true;
        }
        at += size;
    }
    return false;
}

static bool read_mp4_desc_len(const uint8_t *buf, uint32_t len, uint32_t *pos, uint32_t *out_len)
{
    uint32_t dlen = 0;
    for (unsigned b = 0; b < 4; ++b) {
        if (*pos >= len) return false;
        const uint8_t v = buf[(*pos)++];
        dlen = (dlen << 7) | (v & 0x7Fu);
        if (!(v & 0x80u)) {
            *out_len = dlen;
            return true;
        }
    }
    return false;
}

static bool mp4_parse_esds_config(uint32_t start, uint32_t end, uint32_t *rate, uint32_t *ch)
{
    static const uint32_t kRates[13] = {
        96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350
    };
    if (end <= start + 4) return false;
    uint32_t len = end - start - 4;
    if (len > 128) len = 128;
    uint8_t buf[128];
    if (!read_at(start + 4, buf, len)) return false;

    uint32_t p = 0;
    if (p >= len || buf[p++] != 0x03) return false; // ES_DescrTag
    uint32_t es_len = 0;
    if (!read_mp4_desc_len(buf, len, &p, &es_len)) return false;
    const uint32_t es_end = (es_len <= len - p) ? (p + es_len) : len;
    if (p + 3 > es_end) return false;
    p += 2; // ES_ID
    const uint8_t flags = buf[p++];
    if (flags & 0x80u) p += 2; // streamDependenceFlag
    if (flags & 0x40u) {       // URL_Flag
        if (p >= es_end) return false;
        p += 1u + buf[p];
    }
    if (flags & 0x20u) p += 2; // OCRstreamFlag
    if (p > es_end) return false;

    while (p < es_end) {
        const uint8_t tag = buf[p++];
        uint32_t dlen = 0;
        if (!read_mp4_desc_len(buf, es_end, &p, &dlen)) return false;
        const uint32_t child_end = (dlen <= es_end - p) ? (p + dlen) : es_end;
        if (tag == 0x04) { // DecoderConfigDescrTag
            if (p + 13 > child_end) return false;
            p += 13; // objectTypeIndication(1) + streamType(1) + bufferSizeDB(3) + maxBitrate(4) + avgBitrate(4)
            while (p < child_end) {
                const uint8_t ctag = buf[p++];
                uint32_t clen = 0;
                if (!read_mp4_desc_len(buf, child_end, &p, &clen)) return false;
                if (clen > child_end - p) return false;
                if (ctag == 0x05 && clen >= 2) { // DecSpecificInfoTag
                    const unsigned obj_type = buf[p] >> 3;
                    const unsigned sfi = ((buf[p] & 7u) << 1) | (buf[p + 1] >> 7);
                    const unsigned channels = (buf[p + 1] >> 3) & 0x0Fu;
                    if (obj_type == 2 && sfi < 13 && channels >= 1 && channels <= 2) {
                        *rate = kRates[sfi];
                        *ch = channels;
                        return true;
                    }
                    return false;
                }
                p += clen;
            }
            return false;
        }
        p = child_end;
    }
    return false;
}

static bool mp4_seek_sample(uint32_t target);

static bool try_open_mp4(void)
{
    uint8_t hdr[12];
    if (aac.file_size < 16 || !read_at(0, hdr, 12) || memcmp(hdr + 4, "ftyp", 4))
        return false;
    uint32_t moov_s, moov_e;
    if (!mp4_find_child(0, aac.file_size, "moov", &moov_s, &moov_e))
        return false;

    uint32_t at = moov_s;
    while (at + 8 <= moov_e) {
        uint32_t trak_s, trak_e;
        if (!mp4_find_child(at, moov_e, "trak", &trak_s, &trak_e))
            break;
        at = trak_e;
        uint32_t mdia_s, mdia_e, minf_s, minf_e, stbl_s, stbl_e, stsd_s, stsd_e;
        if (!mp4_find_child(trak_s, trak_e, "mdia", &mdia_s, &mdia_e)) continue;
        if (!mp4_find_child(mdia_s, mdia_e, "minf", &minf_s, &minf_e)) continue;
        if (!mp4_find_child(minf_s, minf_e, "stbl", &stbl_s, &stbl_e)) continue;
        if (!mp4_find_child(stbl_s, stbl_e, "stsd", &stsd_s, &stsd_e)) continue;
        if (stsd_s + 8 > stsd_e) continue;

        uint32_t mp4a_s, mp4a_e;
        if (!mp4_find_child(stsd_s + 8, stsd_e, "mp4a", &mp4a_s, &mp4a_e)) continue;
        if (mp4a_s + 28 > mp4a_e) continue;

        uint8_t entry[28];
        if (!read_at(mp4a_s, entry, sizeof(entry))) continue;
        const uint16_t version = be16(entry + 8);
        if (version > 1) continue;
        const uint32_t esds_off = (version == 1) ? 44u : 28u;
        uint32_t rate = be16(entry + 24);
        uint32_t ch = be16(entry + 16);

        uint32_t esds_s, esds_e;
        if (mp4a_s + esds_off <= mp4a_e &&
            mp4_find_child(mp4a_s + esds_off, mp4a_e, "esds", &esds_s, &esds_e)) {
            uint32_t erate = 0, ech = 0;
            if (mp4_parse_esds_config(esds_s, esds_e, &erate, &ech)) {
                rate = erate;
                ch = ech;
            }
        }
        if (ch < 1 || ch > 2 || rate < 8000 || rate > 48000) continue;

        uint32_t stsz_s, stsz_e, stco_s, stco_e, stsc_s, stsc_e;
        bool stco_64 = false;
        if (!mp4_find_child(stbl_s, stbl_e, "stsz", &stsz_s, &stsz_e) || stsz_s + 12 > stsz_e)
            continue;
        if (!mp4_find_child(stbl_s, stbl_e, "stsc", &stsc_s, &stsc_e) || stsc_s + 8 > stsc_e)
            continue;
        if (!mp4_find_child(stbl_s, stbl_e, "stco", &stco_s, &stco_e)) {
            if (!mp4_find_child(stbl_s, stbl_e, "co64", &stco_s, &stco_e))
                continue;
            stco_64 = true;
        }
        if (stco_s + 8 > stco_e) continue;

        uint8_t stsz_h[12], stco_h[8], stsc_h[8];
        if (!read_at(stsz_s, stsz_h, 12) || !read_at(stco_s, stco_h, 8) || !read_at(stsc_s, stsc_h, 8))
            continue;
        const uint32_t fixed = be32(stsz_h + 4);
        const uint32_t scount = be32(stsz_h + 8);
        const uint32_t ccount = be32(stco_h + 4);
        const uint32_t rcount = be32(stsc_h + 4);
        if (!scount || !ccount || !rcount) continue;
        if (!fixed && scount > (stsz_e - (stsz_s + 12u)) / 4u) continue;
        if (ccount > (stco_e - (stco_s + 8u)) / (stco_64 ? 8u : 4u)) continue;
        if (rcount > (stsc_e - (stsc_s + 8u)) / 12u) continue;

        aac.mp4.active = true;
        aac.mp4.sample_count = scount;
        aac.mp4.stsz_offset = stsz_s + 12;
        aac.mp4.stsz_fixed = fixed;
        aac.mp4.stco_offset = stco_s + 8;
        aac.mp4.stco_count = ccount;
        aac.mp4.stco_64 = stco_64;
        aac.mp4.stsc_offset = stsc_s + 8;
        aac.mp4.stsc_count = rcount;
        aac.rate = rate;
        aac.channels = ch;
        const uint64_t total = (uint64_t)scount * 1024ull;
        aac.total_frames = total > UINT32_MAX ? UINT32_MAX : (uint32_t)total;
        return mp4_seek_sample(0);
    }
    return false;
}

static bool mp4_chunk_offset(uint32_t chunk_1based, uint32_t *out)
{
    if (!chunk_1based || chunk_1based > aac.mp4.stco_count) return false;
    uint8_t raw[8];
    if (aac.mp4.stco_64) {
        if (!read_at(aac.mp4.stco_offset + (chunk_1based - 1u) * 8u, raw, 8)) return false;
        if (be32(raw) != 0) return false;
        *out = be32(raw + 4);
    } else {
        if (!read_at(aac.mp4.stco_offset + (chunk_1based - 1u) * 4u, raw, 4)) return false;
        *out = be32(raw);
    }
    return true;
}

static bool mp4_sample_size(uint32_t sample_idx, uint32_t *out)
{
    if (sample_idx >= aac.mp4.sample_count) return false;
    if (aac.mp4.stsz_fixed) {
        *out = aac.mp4.stsz_fixed;
        return true;
    }
    uint8_t raw[4];
    if (!read_at(aac.mp4.stsz_offset + sample_idx * 4u, raw, 4)) return false;
    *out = be32(raw);
    return true;
}

static bool mp4_seek_sample(uint32_t target)
{
    if (target >= aac.mp4.sample_count) return false;
    uint32_t sample_acc = 0;
    for (uint32_t i = 0; i < aac.mp4.stsc_count; ++i) {
        uint8_t cur[12], nxt[12];
        if (!read_at(aac.mp4.stsc_offset + i * 12u, cur, 12)) return false;
        const uint32_t first_chunk = be32(cur);
        const uint32_t spc = be32(cur + 4);
        uint32_t next_chunk = aac.mp4.stco_count + 1u;
        if (i + 1u < aac.mp4.stsc_count) {
            if (!read_at(aac.mp4.stsc_offset + (i + 1u) * 12u, nxt, 12)) return false;
            next_chunk = be32(nxt);
        }
        if (!spc || next_chunk < first_chunk) return false;
        const uint32_t chunks = next_chunk - first_chunk;
        const uint64_t span = (uint64_t)chunks * spc;
        if (target < sample_acc + span) {
            const uint32_t rel = target - sample_acc;
            const uint32_t chunk = first_chunk + rel / spc;
            const uint32_t in_chunk = rel % spc;
            uint32_t off = 0;
            if (!mp4_chunk_offset(chunk, &off)) return false;
            const uint32_t chunk_first = target - in_chunk;
            for (uint32_t s = 0; s < in_chunk; ++s) {
                uint32_t sz = 0;
                if (!mp4_sample_size(chunk_first + s, &sz)) return false;
                off += sz;
            }
            aac.mp4.cur_stsc = i;
            aac.mp4.cur_chunk = chunk;
            aac.mp4.cur_chunk_first_sample = chunk_first;
            aac.mp4.cur_chunk_samples = spc;
            aac.mp4.cur_sample_in_chunk = in_chunk;
            aac.mp4.cur_file_offset = off;
            aac.mp4.sample_index = target;
            return true;
        }
        sample_acc += (uint32_t)span;
    }
    return false;
}

static bool read_at_aligned(uint32_t offset, uint8_t *dst, uint32_t len)
{
    if (!aac.scratch || offset > aac.file_size || len > aac.file_size - offset) return false;
    if (denver_sd_seek(aac.file, (int32_t)offset) != (int32_t)offset) return false;
    while (len > 0) {
        const uint32_t chunk = len > SD_BUF_BYTES ? SD_BUF_BYTES : len;
        if (denver_sd_read(aac.file, aac.scratch->sd_buf, chunk) != (int)chunk) return false;
        memcpy(dst, aac.scratch->sd_buf, chunk);
        dst += chunk;
        len -= chunk;
    }
    return true;
}

static bool mp4_next_packet(uint8_t *buf, uint32_t cap, uint32_t *out_len)
{
    if (aac.mp4.sample_index >= aac.mp4.sample_count) return false;
    uint32_t sz = 0;
    if (!mp4_sample_size(aac.mp4.sample_index, &sz) || sz > cap) return false;
    if (!read_at_aligned(aac.mp4.cur_file_offset, buf, sz)) return false;
    *out_len = sz;
    aac.mp4.cur_file_offset += sz;
    ++aac.mp4.sample_index;
    ++aac.mp4.cur_sample_in_chunk;
    if (aac.mp4.sample_index < aac.mp4.sample_count &&
        aac.mp4.cur_sample_in_chunk >= aac.mp4.cur_chunk_samples) {
        if (!mp4_seek_sample(aac.mp4.sample_index)) return false;
    }
    return true;
}

static bool try_open_adts(void)
{
    uint32_t start = 0;
    uint8_t id3[10];
    if (aac.file_size >= 10 && read_at(0, id3, 10) && !memcmp(id3, "ID3", 3)) {
        const uint32_t sz = (((uint32_t)id3[6] & 0x7Fu) << 21) |
                            (((uint32_t)id3[7] & 0x7Fu) << 14) |
                            (((uint32_t)id3[8] & 0x7Fu) << 7) |
                            ((uint32_t)id3[9] & 0x7Fu);
        start = 10u + sz;
        if (start >= aac.file_size) return false;
    }

    _Alignas(64) uint8_t probe[1024];
    const uint32_t plen = aac.file_size - start > sizeof(probe) ? sizeof(probe) : aac.file_size - start;
    if (plen < 7 || !read_at(start, probe, plen)) return false;

    uint32_t rate = 0, ch = 0, flen = 0;
    uint32_t first_off = UINT32_MAX;
    for (uint32_t i = 0; i + 7 <= plen; ++i) {
        if (parse_adts_header(probe + i, &rate, &ch, &flen)) {
            // Confirm second sync if available
            uint8_t next_h[7];
            const uint32_t next_pos = start + i + flen;
            if (next_pos + 7 <= aac.file_size) {
                uint32_t r2 = 0, c2 = 0, f2 = 0;
                if (!read_at(next_pos, next_h, 7) || !parse_adts_header(next_h, &r2, &c2, &f2) || r2 != rate)
                    continue;
            }
            first_off = start + i;
            break;
        }
    }
    if (first_off == UINT32_MAX) return false;

    // Sample up to 4 ADTS frames across 4 spread positions (0%, 25%, 50%, 75%) so
    // VBR files with quiet intros do not underestimate total frames and truncate.
    const uint32_t payload_bytes = aac.file_size - first_off;
    uint32_t bytes_sum = 0, frames_counted = 0;
    for (unsigned region = 0; region < 4; ++region) {
        uint32_t pos = first_off + (payload_bytes / 4u) * region;
        if (region > 0) {
            const uint32_t slen = aac.file_size - pos > sizeof(probe) ? sizeof(probe) : aac.file_size - pos;
            if (slen < 7 || !read_at(pos, probe, slen)) continue;
            uint32_t found = UINT32_MAX;
            for (uint32_t i = 0; i + 7 <= slen; ++i) {
                uint32_t r = 0, c = 0, f = 0;
                if (parse_adts_header(probe + i, &r, &c, &f) && r == rate && c == ch) {
                    uint8_t next_h[7];
                    const uint32_t np = pos + i + f;
                    if (np + 7 <= aac.file_size) {
                        uint32_t r2 = 0, c2 = 0, f2 = 0;
                        if (!read_at(np, next_h, 7) || !parse_adts_header(next_h, &r2, &c2, &f2) || r2 != rate)
                            continue;
                    }
                    found = pos + i;
                    break;
                }
            }
            if (found == UINT32_MAX) continue;
            pos = found;
        }
        for (unsigned k = 0; k < 4 && pos + 7 <= aac.file_size; ++k) {
            uint8_t h[7];
            uint32_t r = 0, c = 0, f = 0;
            if (!read_at(pos, h, 7) || !parse_adts_header(h, &r, &c, &f) || r != rate) break;
            bytes_sum += f;
            ++frames_counted;
            pos += f;
        }
    }
    if (!frames_counted || !bytes_sum) return false;
    const uint32_t est_packets = muldiv64_32((uint64_t)payload_bytes * frames_counted + (bytes_sum / 2u), bytes_sum);
    aac.data_start = first_off;
    aac.file_pos = first_off;
    denver_sd_seek(aac.file, (int32_t)first_off);
    aac.rate = rate;
    aac.channels = ch;
    const uint64_t total = est_packets ? (uint64_t)est_packets * 1024ull : 1024ull;
    aac.total_frames = total > UINT32_MAX ? UINT32_MAX : (uint32_t)total;
    return true;
}

static bool aac_open(int file, uint32_t *rate, uint32_t *frames)
{
    memset(&aac, 0, sizeof(aac));
    aac.file = file;
    const int sz = denver_sd_size(file);
    if (sz < 16) return false;
    aac.file_size = (uint32_t)sz;
    if (!try_open_mp4() && !try_open_adts()) return false;
    *rate = aac.rate;
    *frames = aac.total_frames;
    return true;
}

static uint32_t aac_scratch_bytes(void)
{
    return (uint32_t)sizeof(struct aac_scratch);
}

static void aac_set_scratch(void *scratch)
{
    aac.scratch = (struct aac_scratch *)scratch;
    aac.dec = AACInitDecoderPre(aac.scratch->decoder_mem, (int)sizeof(aac.scratch->decoder_mem));
    aac.in_len = aac.in_pos = 0;
    aac.pcm_len = aac.pcm_pos = 0;
    if (aac.dec && aac.mp4.active) {
        AACFrameInfo info;
        memset(&info, 0, sizeof(info));
        info.nChans = (int)aac.channels;
        info.sampRateCore = (int)aac.rate;
        info.profile = AAC_PROFILE_LC;
        AACSetRawBlockParams(aac.dec, 0, &info);
    }
}

static bool aac_seek(uint32_t frame)
{
    if (!aac.dec) return false;
    aac.in_len = aac.in_pos = 0;
    aac.pcm_len = aac.pcm_pos = 0;
    AACFlushCodec(aac.dec);
    if (aac.mp4.active) {
        const uint32_t pkt = frame / 1024u;
        return mp4_seek_sample(pkt < aac.mp4.sample_count ? pkt : aac.mp4.sample_count - 1u);
    }
    if (!aac.total_frames) return false;
    const uint32_t span = aac.file_size - aac.data_start;
    uint32_t target = aac.data_start + muldiv64_32((uint64_t)frame * span, aac.total_frames);
    if (target >= aac.file_size) target = aac.data_start;
    // Scan forward for ADTS sync using 64-byte-aligned sd_buf
    const uint32_t slen = aac.scratch ? (aac.file_size - target > SD_BUF_BYTES ? SD_BUF_BYTES : aac.file_size - target) : 0;
    if (slen >= 7 && denver_sd_seek(aac.file, (int32_t)target) == (int32_t)target &&
        denver_sd_read(aac.file, aac.scratch->sd_buf, slen) == (int)slen) {
        const uint8_t *scan = aac.scratch->sd_buf;
        for (uint32_t i = 0; i + 7 <= slen; ++i) {
            uint32_t r, c, f;
            if (parse_adts_header(scan + i, &r, &c, &f) && r == aac.rate) {
                target += i;
                break;
            }
        }
    }
    aac.file_pos = target;
    denver_sd_seek(aac.file, (int32_t)target);
    return true;
}

static bool decode_next_frame(void)
{
    if (!aac.dec || !aac.scratch) return false;
    if (aac.mp4.active) {
        uint32_t pkt_len = 0;
        if (!mp4_next_packet(aac.scratch->inbuf, INBUF_BYTES, &pkt_len)) return false;
        unsigned char *ptr = aac.scratch->inbuf;
        int left = (int)pkt_len;
        if (AACDecode(aac.dec, &ptr, &left, aac.scratch->pcm_out) != ERR_AAC_NONE)
            return false;
    } else {
        bool decoded = false;
        bool force_refill = false;
        for (unsigned tries = 0; tries < 8; ++tries) {
            const uint32_t rem = aac.in_len - aac.in_pos;
            // Lock file_pos onto an exact 512-byte SD sector boundary on the first
            // refill after open/seek, then batch exact 4,096-byte (8-sector) reads
            // matching MP3 cadence (~4 Hz instead of ~32 Hz) to minimize SD-rail noise.
            if ((rem < 1024u || force_refill) && aac.file_pos < aac.file_size) {
                force_refill = false;
                if (aac.in_pos > 0) {
                    if (rem > 0) memmove(aac.scratch->inbuf, aac.scratch->inbuf + aac.in_pos, rem);
                    aac.in_len = rem;
                    aac.in_pos = 0;
                }
                for (unsigned pass = 0; pass < 2 && aac.file_pos < aac.file_size; ++pass) {
                    const uint32_t want = INBUF_BYTES - aac.in_len;
                    const uint32_t avail = aac.file_size - aac.file_pos;
                    const uint32_t mis = aac.file_pos & 511u;
                    uint32_t take = 0;
                    if (mis != 0) {
                        const uint32_t to_sector = 512u - mis;
                        take = to_sector < avail ? to_sector : avail;
                        if (take > want) take = want;
                    } else if (want >= SD_BUF_BYTES) {
                        take = avail < SD_BUF_BYTES ? avail : SD_BUF_BYTES;
                    } else if (want >= 512u && pass == 0) {
                        const uint32_t aligned = want & ~511u;
                        take = avail < aligned ? avail : aligned;
                    } else if (pass == 0 && want > 0) {
                        take = avail < want ? avail : want;
                    }
                    if (!take) break;
                    const int got = denver_sd_read(aac.file, aac.scratch->sd_buf, take);
                    if (got <= 0) return false;
                    memcpy(aac.scratch->inbuf + aac.in_len, aac.scratch->sd_buf, (uint32_t)got);
                    aac.file_pos += (uint32_t)got;
                    aac.in_len += (uint32_t)got;
                    if (mis == 0) break;
                }
            }
            const uint32_t cur_avail = aac.in_len - aac.in_pos;
            if (cur_avail < 7) return false;
            const int sync = AACFindSyncWord(aac.scratch->inbuf + aac.in_pos, (int)cur_avail);
            if (sync < 0) {
                if (aac.file_pos >= aac.file_size) return false;
                aac.in_pos = aac.in_len > 1 ? aac.in_len - 1 : aac.in_len;
                force_refill = true;
                continue;
            }
            aac.in_pos += (uint32_t)sync;
            unsigned char *ptr = aac.scratch->inbuf + aac.in_pos;
            int left = (int)(aac.in_len - aac.in_pos);
            const int err = AACDecode(aac.dec, &ptr, &left, aac.scratch->pcm_out);
            aac.in_pos = (uint32_t)(ptr - aac.scratch->inbuf);
            if (err == ERR_AAC_NONE) {
                decoded = true;
                break;
            }
            if (err == ERR_AAC_INDATA_UNDERFLOW) {
                if (aac.file_pos >= aac.file_size) return false;
                force_refill = true;
                continue;
            }
            // Skip past corrupt sync byte and retry
            if (aac.in_pos < aac.in_len) ++aac.in_pos;
        }
        if (!decoded) return false;
    }

    AACFrameInfo info;
    AACGetLastFrameInfo(aac.dec, &info);
    if (info.outputSamps <= 0 || info.nChans < 1 || info.nChans > 2) return false;
    const uint32_t frames = (uint32_t)(info.outputSamps / info.nChans);
    if (info.nChans == 2) {
        for (uint32_t i = 0; i < frames; ++i) {
            const int32_t l = aac.scratch->pcm_out[i * 2];
            const int32_t r = aac.scratch->pcm_out[i * 2 + 1];
            aac.scratch->pcm_out[i] = (int16_t)((l + r) >> 1);
        }
    }
    aac.pcm_len = frames;
    aac.pcm_pos = 0;
    return true;
}

static bool aac_read(int16_t *output, uint32_t count)
{
    uint32_t written = 0;
    while (written < count) {
        if (aac.pcm_pos == aac.pcm_len) {
            if (!decode_next_frame()) {
                memset(output + written, 0, (count - written) * sizeof(int16_t));
                return true;
            }
        }
        const uint32_t avail = aac.pcm_len - aac.pcm_pos;
        const uint32_t take = (count - written) < avail ? (count - written) : avail;
        memcpy(output + written, aac.scratch->pcm_out + aac.pcm_pos, take * sizeof(int16_t));
        aac.pcm_pos += take;
        written += take;
    }
    return true;
}

static const struct denver_aac_api api = {
    .open = aac_open,
    .scratch_bytes = aac_scratch_bytes,
    .set_scratch = aac_set_scratch,
    .seek = aac_seek,
    .read = aac_read,
};

const struct denver_aac_api *denver_aac_module(void)
{
    return &api;
}

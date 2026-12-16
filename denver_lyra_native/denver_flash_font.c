#include "denver_flash_font.h"
#include "denver_board.h"
#include "lyra_denver_audio.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    SPI_READ = 0x02049880,
    FONT_FLASH_ADDR = 0x7C4000u,
    FONT_FLASH_LIMIT = 0x7FC000u - 0x7C4000u,
    HANGUL_START = 0xAC00u,
    HANGUL_RECORD_BYTES = 15u,
    SPARSE_INDEX_BYTES = 5u,
    CACHE_SLOTS = 64u,
    MAX_GLYPH_BYTES = 36u,
};

struct font_header {
    uint32_t magic;
    uint32_t sparse_count;
    uint32_t sparse_index_off;
    uint32_t sparse_data_off;
    uint32_t hangul_off;
    uint32_t hangul_count;
    uint32_t total_bytes;
    uint32_t digest;
};

struct cache_entry {
    uint16_t codepoint;
    uint8_t adv_w;
    uint8_t box_w;
    uint8_t box_h;
    int8_t ofs_x;
    int8_t ofs_y;
    uint8_t valid;
    uint8_t bpp;
    uint8_t bitmap[MAX_GLYPH_BYTES];
};

static bool s_probed;
static bool s_ready;
static struct font_header s_hdr;
static struct cache_entry *s_cache;
static uint8_t s_next_victim;

// Read arbitrary bytes from SPI NOR flash using <=15-byte PIO chunks
// so we never invoke SPI DMA or require cache-line alignment.
static bool spi_read_pio(uint32_t addr, void *dst, uint32_t len)
{
    int (*const read_flash)(uint32_t, void *, uint32_t) = (void *)(uintptr_t)SPI_READ;
    uint8_t *out = (uint8_t *)dst;
    while (len > 0) {
        const uint32_t chunk = len > 15u ? 15u : len;
        if (read_flash(addr, out, chunk) != 0)
            return false;
        addr += chunk;
        out += chunk;
        len -= chunk;
    }
    return true;
}

static bool ensure_loaded(void)
{
    if (s_probed)
        return s_ready;
    s_probed = true;
    if (!spi_read_pio(FONT_FLASH_ADDR, &s_hdr, sizeof(s_hdr)))
        return false;
    // "DFN1" little-endian = 0x314E4644
    if (s_hdr.magic != 0x314E4644u || s_hdr.total_bytes < sizeof(s_hdr) ||
        s_hdr.total_bytes > FONT_FLASH_LIMIT ||
        s_hdr.sparse_index_off < sizeof(s_hdr) ||
        s_hdr.sparse_data_off < s_hdr.sparse_index_off ||
        s_hdr.hangul_off > s_hdr.total_bytes) {
        return false;
    }
    const uint32_t cache_bytes = CACHE_SLOTS * sizeof(struct cache_entry);
    if (denver_heap_largest_free() <= cache_bytes + 8192u)
        return false;
    s_cache = (struct cache_entry *)denver_alloc(cache_bytes, 64);
    if (!s_cache)
        return false;
    memset(s_cache, 0, cache_bytes);
    s_ready = true;
    return true;
}

void denver_flash_font_prewarm(void)
{
    (void)ensure_loaded();
}

void denver_flash_font_shutdown(void)
{
    if (s_cache) {
        denver_free(s_cache);
        s_cache = NULL;
    }
    s_probed = false;
    s_ready = false;
}

void denver_flash_font_reset(void)
{
    s_cache = NULL;
    s_probed = false;
    s_ready = false;
}

static const struct cache_entry *fetch_glyph(uint32_t cp)
{
    if (!ensure_loaded())
        return NULL;

    // Fully associative 64-slot cache eliminates set-conflict thrashing on
    // multi-script Unicode titles (Latin+Greek+Cyrillic/CJK/Arabic+Hebrew).
    // valid == 1: cached glyph; valid == 2: cached negative miss (avoids
    // repeated blocking SPI NOR reads on unmapped chars like U+00B7 '·').
    struct cache_entry *slot = NULL;
    for (uint32_t i = 0; i < CACHE_SLOTS; ++i) {
        if (s_cache[i].valid && s_cache[i].codepoint == (uint16_t)cp)
            return s_cache[i].valid == 1u ? &s_cache[i] : NULL;
        if (!s_cache[i].valid && !slot)
            slot = &s_cache[i];
    }
    if (!slot) {
        slot = &s_cache[s_next_victim & (CACHE_SLOTS - 1u)];
        s_next_victim = (uint8_t)(s_next_victim + 1u);
    }

    // Keep audio DMA / MP3 ring fed before blocking SPI NOR reads on a miss.
    lyra_denver_audio_poll_during_draw();

    // 1. Direct O(1) lookup for Korean Hangul syllables (U+AC00..U+D7A3)
    if (cp >= HANGUL_START && cp < HANGUL_START + s_hdr.hangul_count) {
        const uint32_t off = s_hdr.hangul_off + (cp - HANGUL_START) * HANGUL_RECORD_BYTES;
        if (off + HANGUL_RECORD_BYTES > s_hdr.total_bytes)
            return NULL;
        uint8_t raw[HANGUL_RECORD_BYTES];
        if (!spi_read_pio(FONT_FLASH_ADDR + off, raw, HANGUL_RECORD_BYTES))
            return NULL;
        const uint8_t w = raw[0] >> 4;
        const uint8_t h = raw[0] & 0x0Fu;
        if (w == 0 || h == 0 || w > 10 || h > 10)
            return NULL;
        slot->codepoint = (uint16_t)cp;
        slot->adv_w = 11;
        slot->box_w = w;
        slot->box_h = h;
        slot->ofs_x = (int8_t)((int)(raw[1] >> 4) - 8);
        slot->ofs_y = (int8_t)((int)(raw[1] & 0x0Fu) - 8);
        slot->bpp = 1;
        memset(slot->bitmap, 0, sizeof(slot->bitmap));
        memcpy(slot->bitmap, raw + 2, HANGUL_RECORD_BYTES - 2);
        slot->valid = 1;
        return slot;
    }

    // 2. Binary search in sparse index (5 bytes/entry: uint16 cp + uint24 offset)
    uint32_t lo = 0;
    uint32_t hi = s_hdr.sparse_count;
    uint32_t data_off = 0;
    bool found = false;
    while (lo < hi) {
        const uint32_t mid = lo + ((hi - lo) >> 1);
        uint8_t entry[SPARSE_INDEX_BYTES];
        const uint32_t idx_addr = FONT_FLASH_ADDR + s_hdr.sparse_index_off + mid * SPARSE_INDEX_BYTES;
        if (!spi_read_pio(idx_addr, entry, SPARSE_INDEX_BYTES))
            return NULL;
        const uint32_t entry_cp = (uint32_t)entry[0] | ((uint32_t)entry[1] << 8);
        if (entry_cp == cp) {
            data_off = (uint32_t)entry[2] | ((uint32_t)entry[3] << 8) | ((uint32_t)entry[4] << 16);
            found = true;
            break;
        }
        if (entry_cp < cp) lo = mid + 1u;
        else hi = mid;
    }
    if (!found) {
        slot->codepoint = (uint16_t)cp;
        slot->valid = 2;
        return NULL;
    }

    const uint32_t rec_off = s_hdr.sparse_data_off + data_off;
    if (rec_off + 3u > s_hdr.total_bytes)
        return NULL;
    uint8_t meta[3];
    if (!spi_read_pio(FONT_FLASH_ADDR + rec_off, meta, 3u))
        return NULL;
    const uint8_t adv_w = meta[0] >> 4;
    const uint8_t w = meta[0] & 0x0Fu;
    const uint8_t h = meta[1] >> 4;
    const int8_t ofs_x = (int8_t)((int)(meta[1] & 0x0Fu) - 8);
    const uint8_t bpp = (meta[2] & 0x80u) ? 2u : 1u;
    const int8_t ofs_y = (int8_t)((int)(meta[2] & 0x0Fu) - 8);
    const uint32_t bytes = ((uint32_t)w * (uint32_t)h * bpp + 7u) >> 3;
    if (bytes > MAX_GLYPH_BYTES || rec_off + 3u + bytes > s_hdr.total_bytes)
        return NULL;

    memset(slot->bitmap, 0, sizeof(slot->bitmap));
    if (bytes > 0 && !spi_read_pio(FONT_FLASH_ADDR + rec_off + 3u, slot->bitmap, bytes))
        return NULL;
    slot->codepoint = (uint16_t)cp;
    slot->adv_w = adv_w ? adv_w : 6;
    slot->box_w = w;
    slot->box_h = h;
    slot->ofs_x = ofs_x;
    slot->ofs_y = ofs_y;
    slot->bpp = bpp;
    slot->valid = 1;
    return slot;
}

static bool flash_font_get_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc_out,
                                     uint32_t unicode_letter, uint32_t unicode_letter_next)
{
    (void)font;
    (void)unicode_letter_next;
    // Fast reject ASCII and FontAwesome PUA symbols without touching flash or heap.
    if (unicode_letter < 0x0100u || unicode_letter >= 0xFFFFu ||
        (unicode_letter >= 0xF000u && unicode_letter <= 0xF8FFu))
        return false;

    const struct cache_entry *g = fetch_glyph(unicode_letter);
    if (!g)
        return false;

    dsc_out->adv_w = g->adv_w;
    dsc_out->box_w = g->box_w;
    dsc_out->box_h = g->box_h;
    dsc_out->ofs_x = g->ofs_x;
    dsc_out->ofs_y = g->ofs_y;
    dsc_out->stride = 0;
    dsc_out->format = LV_FONT_GLYPH_FORMAT_A8;
    dsc_out->is_placeholder = false;
    dsc_out->gid.index = unicode_letter;
    return true;
}

static const void *flash_font_get_glyph_bitmap(lv_font_glyph_dsc_t *g_dsc, lv_draw_buf_t *draw_buf)
{
    const struct cache_entry *g = fetch_glyph(g_dsc->gid.index);
    if (!g || g->box_w == 0 || g->box_h == 0)
        return NULL;

    static const uint8_t lut2[4] = {0x00u, 0x55u, 0xAAu, 0xFFu};
    uint8_t *out = draw_buf->data;
    const uint32_t stride_out = lv_draw_buf_width_to_stride(g->box_w, LV_COLOR_FORMAT_A8);
    uint32_t px_idx = 0;
    if (g->bpp == 2u) {
        for (uint32_t y = 0; y < g->box_h; ++y) {
            uint8_t *row = out + y * stride_out;
            for (uint32_t x = 0; x < g->box_w; ++x) {
                const uint8_t byte = g->bitmap[px_idx >> 2];
                const uint8_t v = (byte >> (6u - (px_idx & 3u) * 2u)) & 3u;
                row[x] = lut2[v];
                ++px_idx;
            }
        }
    } else {
        for (uint32_t y = 0; y < g->box_h; ++y) {
            uint8_t *row = out + y * stride_out;
            for (uint32_t x = 0; x < g->box_w; ++x) {
                const uint8_t byte = g->bitmap[px_idx >> 3];
                row[x] = (byte & (0x80u >> (px_idx & 7u))) ? 0xFFu : 0x00u;
                ++px_idx;
            }
        }
    }
    lv_draw_buf_flush_cache(draw_buf, NULL);
    return draw_buf;
}

extern const lv_font_t lv_font_montserrat_12;

const lv_font_t denver_flash_font = {
    .get_glyph_dsc = flash_font_get_glyph_dsc,
    .get_glyph_bitmap = flash_font_get_glyph_bitmap,
    .release_glyph = NULL,
    .line_height = 15,
    .base_line = 3,
    .subpx = LV_FONT_SUBPX_NONE,
    .kerning = LV_FONT_KERNING_NONE,
    .static_bitmap = 0,
    .underline_position = -1,
    .underline_thickness = 1,
    .dsc = NULL,
    .fallback = &lv_font_montserrat_12,
    .user_data = NULL,
};

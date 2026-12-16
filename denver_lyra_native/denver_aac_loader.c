#include "denver_aac.h"
#include "denver_board.h"
#include "build/denver_aac_capsule.h"

#include <stddef.h>
#include <string.h>

enum {
    SPI_READ = 0x02049880,
    DCACHE_SYNC = 0x02039bd4,
    ICACHE_SYNC = 0x02039b58,
};

volatile uint32_t denver_aac_load_stage;
static uint8_t *image;
static const struct denver_aac_api *api;

void denver_aac_unload(void)
{
    if (image) denver_free(image);
    image = NULL;
    api = NULL;
}

static bool read_header_pio(uint32_t addr, void *dst, uint32_t len)
{
    int (*const read_flash)(uint32_t, void *, uint32_t) = (void *)(uintptr_t)SPI_READ;
    uint8_t *out = (uint8_t *)dst;
    while (len > 0) {
        const uint32_t chunk = len > 15u ? 15u : len;
        if (read_flash(addr, out, chunk) != 0) return false;
        addr += chunk;
        out += chunk;
        len -= chunk;
    }
    return true;
}

static bool load(void)
{
    enum { HEADER_BYTES = 32 };
    uint32_t header[8];
    int (*const read_flash)(uint32_t, void *, uint32_t) = (void *)(uintptr_t)SPI_READ;
    denver_aac_load_stage = 1;
    if (!read_header_pio(AAC_FLASH, header, HEADER_BYTES) ||
        header[0] != 0x3252594cu || header[1] != AAC_IMAGE_BYTES ||
        header[2] != AAC_MEMORY_BYTES || header[3] != AAC_ENTRY ||
        header[4] != AAC_RELOCATIONS || header[5] != AAC_DIGEST ||
        header[6] != AAC_BODY_BYTES || header[7] != 0)
        return false;
    const uint32_t raw_capacity = AAC_MEMORY_BYTES > AAC_PADDED_BYTES
        ? AAC_MEMORY_BYTES : AAC_PADDED_BYTES;
    const uint32_t capacity = (raw_capacity + 63u) & ~63u;
    denver_aac_load_stage = 2;
    image = denver_alloc(capacity, 64);
    if (!image) return false;
    denver_aac_load_stage = 3;
    for (uint32_t at = 0; at < AAC_PADDED_BYTES; at += 512) {
        const uint32_t left = AAC_PADDED_BYTES - at;
        if (read_flash(AAC_FLASH + HEADER_BYTES + at, image + at,
                       left < 512 ? left : 512) != 0)
            goto failed;
    }
    denver_aac_load_stage = 4;
    uint32_t digest = 2166136261u;
    for (uint32_t at = 0; at < AAC_BODY_BYTES; ++at)
        digest = (digest ^ image[at]) * 16777619u;
    if (digest != AAC_DIGEST) goto failed;
    const uint32_t *relocation = (const uint32_t *)(image + AAC_IMAGE_BYTES);
    for (uint32_t i = 0; i < AAC_RELOCATIONS; ++i) {
        const uint32_t offset = relocation[i * 2], addend = relocation[i * 2 + 1];
        if ((offset & 3) || offset > AAC_IMAGE_BYTES - 4 || addend > AAC_MEMORY_BYTES)
            goto failed;
        *(uint32_t *)(image + offset) = (uint32_t)(uintptr_t)(image + addend);
    }
    memset(image + AAC_IMAGE_BYTES, 0, capacity - AAC_IMAGE_BYTES);
    ((void (*)(void *, uint32_t))(uintptr_t)DCACHE_SYNC)(image, capacity);
    ((void (*)(void *, uint32_t))(uintptr_t)ICACHE_SYNC)(image, AAC_IMAGE_BYTES);
    api = ((const struct denver_aac_api *(*)(void))(uintptr_t)(image + AAC_ENTRY))();
    return true;

failed:
    denver_aac_unload();
    return false;
}

bool denver_aac_open(int file, uint32_t *rate, uint32_t *frames)
{
    if (!api && !load()) return false;
    denver_aac_load_stage = 5;
    if (!api->open(file, rate, frames)) return false;
    denver_aac_load_stage = 6;
    return true;
}

uint32_t denver_aac_scratch_bytes(void) { return api->scratch_bytes(); }
void denver_aac_set_scratch(void *scratch) { api->set_scratch(scratch); }
bool denver_aac_seek(uint32_t frame) { return api->seek(frame); }
bool denver_aac_read(int16_t *output, uint32_t count) { return api->read(output, count); }

#include "denver_flac.h"
#include "denver_board.h"
#include "build/denver_flac_capsule.h"

#include <stddef.h>
#include <string.h>

enum {
    SPI_READ = 0x02049880,
    DCACHE_SYNC = 0x02039bd4,
    ICACHE_SYNC = 0x02039b58,
};

static uint8_t *image;
static const struct denver_flac_api *api;

void denver_flac_unload(void)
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
    if (!read_header_pio(FLAC_FLASH, header, HEADER_BYTES) ||
        header[0] != 0x3252594cu || header[1] != FLAC_IMAGE_BYTES ||
        header[2] != FLAC_MEMORY_BYTES || header[3] != FLAC_ENTRY ||
        header[4] != FLAC_RELOCATIONS || header[5] != FLAC_DIGEST ||
        header[6] != FLAC_BODY_BYTES || header[7] != 0)
        return false;
    const uint32_t raw_capacity = FLAC_MEMORY_BYTES > FLAC_PADDED_BYTES
        ? FLAC_MEMORY_BYTES : FLAC_PADDED_BYTES;
    const uint32_t capacity = (raw_capacity + 63u) & ~63u;
    image = denver_alloc(capacity, 64);
    if (!image) return false;
    for (uint32_t at = 0; at < FLAC_PADDED_BYTES; at += 512) {
        const uint32_t left = FLAC_PADDED_BYTES - at;
        if (read_flash(FLAC_FLASH + HEADER_BYTES + at, image + at,
                       left < 512 ? left : 512) != 0)
            goto failed;
    }
    uint32_t digest = 2166136261u;
    for (uint32_t at = 0; at < FLAC_BODY_BYTES; ++at)
        digest = (digest ^ image[at]) * 16777619u;
    if (digest != FLAC_DIGEST) goto failed;
    const uint32_t *relocation = (const uint32_t *)(image + FLAC_IMAGE_BYTES);
    for (uint32_t i = 0; i < FLAC_RELOCATIONS; ++i) {
        const uint32_t offset = relocation[i * 2], addend = relocation[i * 2 + 1];
        if ((offset & 3) || offset > FLAC_IMAGE_BYTES - 4 || addend > FLAC_MEMORY_BYTES)
            goto failed;
        *(uint32_t *)(image + offset) = (uint32_t)(uintptr_t)(image + addend);
    }
    memset(image + FLAC_IMAGE_BYTES, 0, capacity - FLAC_IMAGE_BYTES);
    ((void (*)(void *, uint32_t))(uintptr_t)DCACHE_SYNC)(image, capacity);
    ((void (*)(void *, uint32_t))(uintptr_t)ICACHE_SYNC)(image, FLAC_IMAGE_BYTES);
    api = ((const struct denver_flac_api *(*)(void))(uintptr_t)(image + FLAC_ENTRY))();
    return true;

failed:
    denver_flac_unload();
    return false;
}

bool denver_flac_open(int file, uint32_t *rate, uint32_t *frames)
{
    if (!api && !load()) return false;
    return api->open(file, rate, frames);
}

uint32_t denver_flac_scratch_bytes(void) { return api->scratch_bytes(); }
void denver_flac_set_scratch(void *scratch) { api->set_scratch(scratch); }
bool denver_flac_seek(uint32_t frame) { return api->seek(frame); }
bool denver_flac_read(int16_t *output, uint32_t count) { return api->read(output, count); }

#include "denver_alac.h"
#include "denver_board.h"
#include "build/denver_alac_capsule.h"

#include <stddef.h>
#include <string.h>

enum {
    SPI_READ = 0x02049880,
    DCACHE_SYNC = 0x02039bd4,
    ICACHE_SYNC = 0x02039b58,
};

// Distinguish capsule I/O and validation from a rejected media header.
volatile uint32_t denver_alac_load_stage;
static uint8_t *image;
static const struct denver_alac_api *api;

void denver_alac_unload(void)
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
    denver_alac_load_stage = 1;
    if (!read_header_pio(ALAC_FLASH, header, HEADER_BYTES) ||
        header[0] != 0x3252594cu || header[1] != ALAC_IMAGE_BYTES ||
        header[2] != ALAC_MEMORY_BYTES || header[3] != ALAC_ENTRY ||
        header[4] != ALAC_RELOCATIONS || header[5] != ALAC_DIGEST ||
        header[6] != ALAC_BODY_BYTES || header[7] != 0)
        return false;
    const uint32_t raw_capacity = ALAC_MEMORY_BYTES > ALAC_PADDED_BYTES
        ? ALAC_MEMORY_BYTES : ALAC_PADDED_BYTES;
    const uint32_t capacity = (raw_capacity + 63u) & ~63u;
    denver_alac_load_stage = 2;
    image = denver_alloc(capacity, 64);
    if (!image) return false;
    denver_alac_load_stage = 3;
    for (uint32_t at = 0; at < ALAC_PADDED_BYTES; at += 512) {
        const uint32_t left = ALAC_PADDED_BYTES - at;
        if (read_flash(ALAC_FLASH + HEADER_BYTES + at, image + at,
                       left < 512 ? left : 512) != 0)
            goto failed;
    }
    denver_alac_load_stage = 4;
    uint32_t digest = 2166136261u;
    for (uint32_t at = 0; at < ALAC_BODY_BYTES; ++at)
        digest = (digest ^ image[at]) * 16777619u;
    if (digest != ALAC_DIGEST) goto failed;
    const uint32_t *relocation = (const uint32_t *)(image + ALAC_IMAGE_BYTES);
    for (uint32_t i = 0; i < ALAC_RELOCATIONS; ++i) {
        const uint32_t offset = relocation[i * 2], addend = relocation[i * 2 + 1];
        if ((offset & 3) || offset > ALAC_IMAGE_BYTES - 4 || addend > ALAC_MEMORY_BYTES)
            goto failed;
        *(uint32_t *)(image + offset) = (uint32_t)(uintptr_t)(image + addend);
    }
    memset(image + ALAC_IMAGE_BYTES, 0, capacity - ALAC_IMAGE_BYTES);
    ((void (*)(void *, uint32_t))(uintptr_t)DCACHE_SYNC)(image, capacity);
    ((void (*)(void *, uint32_t))(uintptr_t)ICACHE_SYNC)(image, ALAC_IMAGE_BYTES);
    api = ((const struct denver_alac_api *(*)(void))(uintptr_t)(image + ALAC_ENTRY))();
    return true;

failed:
    denver_alac_unload();
    return false;
}

bool denver_alac_open(int file, uint32_t *rate, uint32_t *frames)
{
    if (!api && !load()) return false;
    denver_alac_load_stage = 5;
    if (!api->open(file, rate, frames)) return false;
    denver_alac_load_stage = 6;
    return true;
}

uint32_t denver_alac_scratch_bytes(void) { return api->scratch_bytes(); }
void denver_alac_set_scratch(void *scratch) { api->set_scratch(scratch); }
bool denver_alac_seek(uint32_t frame) { return api->seek(frame); }
bool denver_alac_read(int16_t *output, uint32_t count) { return api->read(output, count); }

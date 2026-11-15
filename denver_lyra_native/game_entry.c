#include <stdint.h>

#ifndef LOADER_BYTES
#error LOADER_BYTES must match the padded flash loader
#endif
#ifndef LOADER_DIGEST
#error LOADER_DIGEST must match the padded flash loader
#endif

enum {
    LOADER_FLASH = 0x739000,
    SPI_READ = 0x02049880,
    HEAP_ALLOC = 0x0204afb4,
    HEAP_FREE = 0x0204b098,
    DCACHE_SYNC = 0x02039bd4,
    ICACHE_SYNC = 0x02039b58,
};

void denver_game_entry(void)
{
    uint8_t *loader = ((void *(*)(uint32_t, uint32_t))(uintptr_t)HEAP_ALLOC)(LOADER_BYTES, 64);
    if (!loader)
        return;

    int (*const spi_read)(uint32_t, void *, uint32_t) = (void *)(uintptr_t)SPI_READ;
    for (unsigned offset = 0; offset < LOADER_BYTES; offset += 512) {
        if (spi_read(LOADER_FLASH + offset, loader + offset, 512) != 0)
            goto cleanup;
    }

    uint32_t digest = 2166136261u;
    for (unsigned i = 0; i < LOADER_BYTES; ++i)
        digest = (digest ^ loader[i]) * 16777619u;
    if (digest != LOADER_DIGEST)
        goto cleanup;

    ((void (*)(void *, uint32_t))(uintptr_t)DCACHE_SYNC)(loader, LOADER_BYTES);
    ((void (*)(void *, uint32_t))(uintptr_t)ICACHE_SYNC)(loader, LOADER_BYTES);
    ((void (*)(void))(uintptr_t)loader)();

cleanup:
    ((void (*)(void *))(uintptr_t)HEAP_FREE)(loader);
}

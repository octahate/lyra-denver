#include <stdint.h>
#include <stdbool.h>

enum {
    FLASH_APP = 0x73a000,
    FLASH_END = 0x800000,
    APP_MAGIC = 0x3252594c,  // LYR2
    MAX_MEMORY = 0x200000,
    APP_STACK_BYTES = 16 * 1024,
    SPI_READ = 0x02049880,
    HEAP_ALLOC = 0x0204afb4,
    HEAP_FREE = 0x0204b098,
    DCACHE_SYNC = 0x02039bd4,
    ICACHE_SYNC = 0x02039b58,
    LCD_ACQUIRE = 0x0201e3e4,
    LCD_PRESENT = 0x0201f3b8,
    LCD_PENDING = 0x0209e068,
    LCD_POOL_MODE = 0x0209e975,
    LCD_FREE_LIST_0 = 0x020a2844,
    LCD_FREE_LIST_1 = 0x020a28e8,
    LCD_BUFFER_A = 0x020b1fc0,
    LCD_BUFFER_B = 0x020cffc0,
    LCD_BUFFER_C = 0x020edfc0,
};

extern uint32_t denver_call_with_stack(uintptr_t entry, uintptr_t stack_top, unsigned installed);

struct app_header {
    uint32_t magic;
    uint32_t image_bytes;
    uint32_t memory_bytes;
    uint32_t entry;
    uint32_t relocation_count;
    uint32_t digest;
    uint32_t stored_bytes;
    uint32_t compression;
};

struct relative_relocation {
    uint32_t offset;
    uint32_t addend;
};

struct flash_stream {
    int (*read)(uint32_t, void *, uint32_t);
    uint8_t *buffer;
    uint32_t address;
    uint32_t remaining;
    uint32_t length;
    uint32_t position;
};

static int next_byte(struct flash_stream *stream)
{
    if (!stream->remaining)
        return -1;
    if (stream->position == stream->length) {
        const uint32_t count = stream->remaining < 512 ? stream->remaining : 512;
        if (stream->read(stream->address, stream->buffer, (count + 15) & ~15u) != 0)
            return -1;
        stream->address += count;
        stream->length = count;
        stream->position = 0;
    }
    --stream->remaining;
    return stream->buffer[stream->position++];
}

static bool extend_length(struct flash_stream *stream, uint32_t *length, uint32_t capacity)
{
    for (;;) {
        const int extension = next_byte(stream);
        if (extension < 0 || (uint32_t)extension > capacity - *length)
            return false;
        *length += (unsigned)extension;
        if (extension != 255)
            return true;
    }
}

static bool decode_lz4(struct flash_stream *stream, uint8_t *output, uint32_t capacity)
{
    uint32_t written = 0;
    while (stream->remaining) {
        const int token = next_byte(stream);
        if (token < 0)
            return false;
        uint32_t literal = (unsigned)token >> 4;
        uint32_t available = capacity - written;
        if (literal > available || (literal == 15 && !extend_length(stream, &literal, available)))
            return false;
        while (literal--) {
            const int byte = next_byte(stream);
            if (byte < 0)
                return false;
            output[written++] = (uint8_t)byte;
        }
        if (!stream->remaining)
            return written == capacity;

        const int low = next_byte(stream);
        const int high = next_byte(stream);
        if (low < 0 || high < 0)
            return false;
        const uint32_t distance = (unsigned)low | ((unsigned)high << 8);
        if (!distance || distance > written)
            return false;
        uint32_t match = ((unsigned)token & 15) + 4;
        available = capacity - written;
        if (match > available || (match == 19 && !extend_length(stream, &match, available)))
            return false;
        while (match--) {
            output[written] = output[written - distance];
            ++written;
        }
    }
    return false;
}

static void paint_pink_splash(void)
{
    const volatile uintptr_t *pending = (const volatile uintptr_t *)(uintptr_t)LCD_PENDING;
    if (!*pending) {
        const volatile uint8_t *mode = (const volatile uint8_t *)(uintptr_t)LCD_POOL_MODE;
        const uintptr_t list = *mode ? LCD_FREE_LIST_0 : LCD_FREE_LIST_1;
        if (!*(const volatile uintptr_t *)list)
            return;
    }
    const uintptr_t frame = ((uintptr_t (*)(unsigned))(uintptr_t)LCD_ACQUIRE)(0);
    if (frame != LCD_BUFFER_A && frame != LCD_BUFFER_B && frame != LCD_BUFFER_C)
        return;
    uint8_t *dst = (uint8_t *)frame;
    const uint32_t luma_bytes = 256u * 320u;
    const uint32_t chroma_bytes = 256u * 160u;
    // Exact NV21 for Lyra Light Mode Cotton-Candy Pink #FFD9EC: Y=0xD6, V=0x8F, U=0x83.
    for (uint32_t i = 0; i < luma_bytes; ++i)
        dst[i] = 0xD6u;
    uint8_t *chroma = dst + luma_bytes;
    for (uint32_t i = 0; i < chroma_bytes; i += 2) {
        chroma[i] = 0x8Fu;
        chroma[i + 1] = 0x83u;
    }
    ((void (*)(uintptr_t))(uintptr_t)LCD_PRESENT)(frame);
}

// Called by the stock game launcher. Returning restores Denver's main menu.
#if defined(__or1k__)
__attribute__((section(".text.startup")))
#endif
void denver_flash_entry(void)
{
    paint_pink_splash();
    int (*const spi_read)(uint32_t, void *, uint32_t) = (void *)(uintptr_t)SPI_READ;
    void (*const free_memory)(void *) = (void *)(uintptr_t)HEAP_FREE;
    uint8_t header_buffer[64 + 63];
    const struct app_header *header = (void *)(((uintptr_t)header_buffer + 63) & ~(uintptr_t)63);
    if (spi_read(FLASH_APP, (void *)header, sizeof(*header)) != 0 || header->magic != APP_MAGIC)
        return;

    const uint32_t flash_limit = FLASH_END - FLASH_APP - sizeof(*header);
    if (header->image_bytes < 4 || header->image_bytes > MAX_MEMORY || header->image_bytes % 4 ||
        header->memory_bytes < header->image_bytes || header->memory_bytes > MAX_MEMORY ||
        header->entry > header->image_bytes - 4 || header->entry % 4 ||
        !header->stored_bytes || header->stored_bytes > flash_limit || header->compression > 1 ||
        header->relocation_count > (MAX_MEMORY - header->image_bytes) / sizeof(struct relative_relocation))
        return;

    const uint32_t payload_bytes = header->image_bytes +
                                   header->relocation_count * sizeof(struct relative_relocation);
    const uint32_t stored_bytes = (header->stored_bytes + 15) & ~15u;
    const uint32_t raw_bytes = (payload_bytes + 15) & ~15u;
    if (stored_bytes > flash_limit || (!header->compression && header->stored_bytes != payload_bytes))
        return;
    const uint32_t allocation = raw_bytes > header->memory_bytes ? raw_bytes : header->memory_bytes;
    const uint32_t stack_top = ((allocation + 63) & ~63u) + APP_STACK_BYTES;
    uint8_t *app = ((void *(*)(uint32_t, uint32_t))(uintptr_t)HEAP_ALLOC)(stack_top, 64);
    if (!app)
        return;
    if (header->compression) {
        uint8_t buffer[512 + 63];
        struct flash_stream stream = {
            .read = spi_read,
            .buffer = (void *)(((uintptr_t)buffer + 63) & ~(uintptr_t)63),
            .address = FLASH_APP + sizeof(*header),
            .remaining = header->stored_bytes,
        };
        if (!decode_lz4(&stream, app, payload_bytes))
            goto cleanup;
    } else {
        for (uint32_t i = 0; i < stored_bytes; i += 512) {
            const uint32_t left = stored_bytes - i;
            if (spi_read(FLASH_APP + sizeof(*header) + i, app + i, left < 512 ? left : 512) != 0)
                goto cleanup;
        }
    }

    uint32_t digest = 2166136261u;
    for (uint32_t i = 0; i < payload_bytes; ++i)
        digest = (digest ^ app[i]) * 16777619u;
    if (digest != header->digest)
        goto cleanup;

    const struct relative_relocation *relocation = (void *)(app + header->image_bytes);
    for (uint32_t i = 0; i < header->relocation_count; ++i) {
        const uint32_t offset = relocation[i].offset;
        const uint32_t addend = relocation[i].addend;
        if (offset > header->image_bytes - 4 || offset % 4 || addend > header->memory_bytes)
            goto cleanup;
        *(uint32_t *)(app + offset) = (uint32_t)(uintptr_t)(app + addend);
    }
    for (uint32_t i = header->image_bytes; i < header->memory_bytes; ++i)
        app[i] = 0;

    ((void (*)(void *, uint32_t))(uintptr_t)DCACHE_SYNC)(app, header->image_bytes);
    ((void (*)(void *, uint32_t))(uintptr_t)ICACHE_SYNC)(app, header->image_bytes);
    denver_call_with_stack((uintptr_t)(app + header->entry), (uintptr_t)(app + stack_top), 1);

cleanup:
    free_memory(app);
}

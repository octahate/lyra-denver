#include "denver_sd.h"

#include <string.h>

enum {
    SD_OPEN = 0x0207024c,
    SD_CLOSE = 0x02070314,
    SD_READ = 0x0207038c,
    SD_WRITE = 0x02070404,
    SD_SEEK = 0x0207047c,
    SD_SIZE = 0x0207072c,
    FAT_DIR_OPEN = 0x02074658,
    FAT_DIR_CLOSE = 0x02074748,
    FAT_DIR_READ = 0x02074784,
    FAT_OEM_TO_UNICODE = 0x02075fe8,
    SD_SECTOR_READ = 0x02049550,
    SD_CONTROLLER_STATE = 0x0209ec20,
};

// Stock 0x0206cc78 writes (144 MHz / requested Hz) - 1 to SPR 0x9888.
// It sets CFG0 bit 3 for the 48 MHz branch and clears it for 24 MHz.
// The divider itself read back as zero on the device.
enum { SD_CLOCK_48_MHZ = 2, SD_CLOCK_24_MHZ = 5 };
#if defined(__or1k__)
static int saved_clock = -1;
#endif

bool denver_sd_controller_ready(void)
{
    // Card state at 0x0209ec20: a nonzero sector count and state 1–3
    // indicate successful initialization and a live transfer mode.
    const uintptr_t state = SD_CONTROLLER_STATE;
    const uint8_t mode = *(volatile const uint8_t *)(state + 2);
    return mode >= 1 && mode <= 3 && *(volatile const uint32_t *)(state + 4) != 0;
}

static int configured_clock_divider(void)
{
#if defined(__or1k__)
    uint32_t config;
    __asm__ volatile("l.mfspr %0,r0,0x9880" : "=r"(config) :: "memory");
    if (config & 1u) return config & 8u ? SD_CLOCK_48_MHZ : SD_CLOCK_24_MHZ;
#endif
    return -1;
}

int denver_sd_stock_clock_divider(void)
{
    return denver_sd_controller_ready() ? configured_clock_divider() : -1;
}

bool denver_sd_probe_card(void)
{
    // Bypass FatFs's cache to check that the physical card still responds.
    // Use the same aligned, read-only sector operation as the USB SD probe.
    static _Alignas(64) uint8_t sector[512];
    return denver_sd_controller_ready() &&
           ((int (*)(void *, uint32_t, uint32_t))(uintptr_t)SD_SECTOR_READ)(sector, 0, 1) == 0;
}

int denver_sd_slow_clock_begin(unsigned factor)
{
#if defined(__or1k__)
    if (factor != 2 && factor != 4) return -1;
    if (saved_clock >= 0) return saved_clock;
    const int divider = denver_sd_stock_clock_divider();
    if (divider < 0) return -1;
    saved_clock = divider;
    // Scale the stock divisor using only the clock register. The file
    // operation that found the test marker has already completed.
    const unsigned test_clock = factor * ((unsigned)divider + 1) - 1;
    __asm__ volatile("l.mtspr r0,%0,0x9888" :: "r"(test_clock) : "memory");
    return divider;
#else
    (void)factor;
#endif
    return -1;
}

void denver_sd_slow_clock_end(void)
{
#if defined(__or1k__)
    if (saved_clock < 0) return;
    // After removal the driver can mark the card offline while the clock
    // is still set to our test divider. Restore it before returning.
    const int current = configured_clock_divider();
    if (current == saved_clock)
        __asm__ volatile("l.mtspr r0,%0,0x9888" :: "r"(saved_clock) : "memory");
    saved_clock = -1;
#endif
}

struct stock_file_info {
    uint32_t size;
    uint16_t date;
    uint16_t time;
    uint8_t attributes;
    char short_name[13];
    char name[256];
};

_Static_assert(sizeof(struct denver_directory) == 52, "Denver FatFs DIR size");
_Static_assert(sizeof(struct stock_file_info) == 280, "Denver FatFs FILINFO size");

int denver_sd_open(const char *path)
{
    return ((int (*)(const char *, unsigned))(uintptr_t)SD_OPEN)(path, 1);
}

static int open_metadata(const char *name, unsigned mode)
{
    static int in_folder = -1;
    if (in_folder < 0) {
        struct denver_directory directory;
        in_folder = denver_directory_open(&directory, "LYRA") == 0;
        if (in_folder) denver_directory_close(&directory);
    }
    char path[sizeof("LYRA/XXXXXXXX.XXX")] = "LYRA/";
    if (strlen(name) >= sizeof(path) - 5) return -1;
    strcpy(path + 5, name);
    return ((int (*)(const char *, unsigned))(uintptr_t)SD_OPEN)(in_folder ? path : name, mode);
}

int denver_sd_open_metadata(const char *name)
{
    return open_metadata(name, 1);
}

int denver_sd_open_state(const char *name, int create)
{
    // FA_WRITE with FA_CREATE_NEW or FA_OPEN_EXISTING.
    return open_metadata(name, create ? 6 : 2);
}

int denver_sd_write(int file, const void *buffer, uint32_t length)
{
    return ((int (*)(int, const void *, uint32_t))(uintptr_t)SD_WRITE)(file, buffer, length);
}

int denver_sd_read(int file, void *buffer, uint32_t length)
{
    return ((int (*)(int, void *, uint32_t))(uintptr_t)SD_READ)(file, buffer, length);
}

int denver_sd_seek(int file, int32_t offset)
{
    return ((int (*)(int, int32_t, unsigned))(uintptr_t)SD_SEEK)(file, offset, 0);
}

int denver_sd_size(int file)
{
    return ((int (*)(int))(uintptr_t)SD_SIZE)(file);
}

int denver_sd_close(int file)
{
    return ((int (*)(int))(uintptr_t)SD_CLOSE)(file);
}

int denver_directory_open(struct denver_directory *directory, const char *path)
{
    return -((int (*)(struct denver_directory *, const char *))(uintptr_t)FAT_DIR_OPEN)(directory, path);
}

int denver_directory_close(struct denver_directory *directory)
{
    return -((int (*)(struct denver_directory *))(uintptr_t)FAT_DIR_CLOSE)(directory);
}

static void copy_name(char *output, const char *source, unsigned size)
{
    unsigned i = 0;
    while (i + 1 < size && source[i]) {
        output[i] = source[i];
        ++i;
    }
    output[i] = '\0';
}

int denver_directory_next(struct denver_directory *directory, struct denver_dir_entry *entry)
{
    struct stock_file_info info;
    info.short_name[0] = '\0';
    info.name[0] = '\0';
    const int result = ((int (*)(struct denver_directory *, struct stock_file_info *))
                        (uintptr_t)FAT_DIR_READ)(directory, &info);
    if (result != 0)
        return -result;
    if (!info.short_name[0] && !info.name[0])
        return 0;

    entry->size = info.size;
    entry->attributes = info.attributes;
    copy_name(entry->short_name, info.short_name[0] ? info.short_name : info.name, sizeof(entry->short_name));
    copy_name(entry->name, info.name[0] ? info.name : info.short_name, sizeof(entry->name));
    return 1;
}

void denver_directory_display_name(const struct denver_dir_entry *entry, char *output, unsigned capacity)
{
    const unsigned char *source = (const unsigned char *)entry->name;
    unsigned used = 0;
    while (*source && used + 1 < capacity) {
        unsigned code = *source++;
        if (code >= 0x80) {
            if (code == 0x80) {
                code = 0x20ac;
            } else {
                if (!*source) break;
                const unsigned pair = (code << 8) | *source++;
                code = ((unsigned (*)(unsigned, unsigned))(uintptr_t)FAT_OEM_TO_UNICODE)(pair, 936);
            }
        }
        if (code < 32 || code == 127) {
            used = 0;
            break;
        }
        const unsigned bytes = code < 0x80 ? 1 : code < 0x800 ? 2 : 3;
        if (bytes >= capacity - used) break;
        if (bytes == 3) output[used++] = (char)(0xe0 | (code >> 12));
        if (bytes == 2) output[used++] = (char)(0xc0 | (code >> 6));
        if (bytes == 3) output[used++] = (char)(0x80 | ((code >> 6) & 0x3f));
        output[used++] = (char)(bytes == 1 ? code : 0x80 | (code & 0x3f));
    }
    if (!used) copy_name(output, entry->short_name, capacity);
    else output[used] = '\0';
}

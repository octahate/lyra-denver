#ifndef LYRA_DENVER_SD_H
#define LYRA_DENVER_SD_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct denver_directory {
    uint32_t stock[13];
};

struct denver_dir_entry {
    uint32_t size;
    uint16_t date;
    uint16_t time;
    uint8_t attributes;
    char short_name[13];
    // Stock FatFs emits its OEM encoding. Use the short name to open the file.
    char name[256];
};

enum { DENVER_SD_DIRECTORY = 0x10 };

int denver_sd_open(const char *path);
int denver_sd_open_metadata(const char *name);
int denver_sd_open_state(const char *name, int create);
int denver_sd_write(int file, const void *buffer, uint32_t length);
int denver_sd_read(int file, void *buffer, uint32_t length);
int denver_sd_seek(int file, int32_t offset);
int denver_sd_size(int file);
int denver_sd_close(int file);
bool denver_sd_controller_ready(void);
bool denver_sd_probe_card(void);
int denver_sd_stock_clock_divider(void);
int denver_sd_slow_clock_begin(unsigned factor);
void denver_sd_slow_clock_end(void);

int denver_directory_open(struct denver_directory *directory, const char *path);
// Returns 1 for an entry, 0 at end of directory, or a negative FatFs result.
int denver_directory_next(struct denver_directory *directory, struct denver_dir_entry *entry);
int denver_directory_close(struct denver_directory *directory);
// Convert a stock directory name to UTF-8 without splitting a character.
void denver_directory_display_name(const struct denver_dir_entry *entry, char *output, unsigned capacity);

#ifdef __cplusplus
}
#endif

#endif

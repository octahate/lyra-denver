#pragma once

#include <stdbool.h>
#include <stdint.h>

bool denver_flac_open(int file, uint32_t *rate, uint32_t *frames);
uint32_t denver_flac_scratch_bytes(void);
void denver_flac_set_scratch(void *scratch);
bool denver_flac_seek(uint32_t frame);
bool denver_flac_read(int16_t *output, uint32_t count);

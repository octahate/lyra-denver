#pragma once

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

extern "C" void denver_state_enable();
extern "C" uint32_t denver_state_status();
bool denver_state_enabled();
uint32_t denver_state_crc32(uint32_t crc, const void *data, size_t size);
bool denver_state_load_volume(uint8_t &volume, uint8_t &limit);
void denver_state_save_volume(uint8_t volume, uint8_t limit);
bool denver_state_load_equalizer(uint8_t &preset, int16_t (&bands)[5], uint8_t preset_count);
void denver_state_save_equalizer(uint8_t preset, const int16_t (&bands)[5]);
bool denver_state_load_gui(uint16_t &bits);
void denver_state_save_gui(uint16_t bits);
esp_err_t denver_state_flush();

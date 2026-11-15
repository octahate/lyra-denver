#pragma once
#include <stdbool.h>
#include <stdint.h>

bool denver_alac_open(int file, uint32_t *rate, uint32_t *frames);
uint32_t denver_alac_scratch_bytes(void);
void denver_alac_set_scratch(void *scratch);
bool denver_alac_seek(uint32_t frame);
bool denver_alac_read(int16_t *output, uint32_t count);
void denver_alac_unload(void);
extern volatile uint32_t denver_alac_load_stage;

struct denver_alac_api {
    bool (*open)(int file, uint32_t *rate, uint32_t *frames);
    uint32_t (*scratch_bytes)(void);
    void (*set_scratch)(void *scratch);
    bool (*seek)(uint32_t frame);
    bool (*read)(int16_t *output, uint32_t count);
};

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { DENVER_EQ_BANDS = 5 };
bool denver_eq_set(const int16_t gains[DENVER_EQ_BANDS]);
void denver_eq_reset(void);
void denver_eq_pcm16(uint32_t rate, int16_t *samples, unsigned count);
void denver_eq_pcm28(uint32_t rate, int32_t *samples, unsigned count);

#ifdef __cplusplus
}
#endif

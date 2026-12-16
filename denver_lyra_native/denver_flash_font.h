#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const lv_font_t denver_flash_font;
void denver_flash_font_prewarm(void);
void denver_flash_font_shutdown(void);
void denver_flash_font_reset(void);

#ifdef __cplusplus
}
#endif

#ifndef LYRA_DENVER_BOARD_H
#define LYRA_DENVER_BOARD_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    LYRA_WIDTH = 240,
    LYRA_HEIGHT = 320,
    DENVER_WIDTH = 240,
    DENVER_HEIGHT = 320,
    DENVER_STRIDE = 256,
    DENVER_FRAME_BYTES = DENVER_STRIDE * (DENVER_HEIGHT + DENVER_HEIGHT / 2),
};

struct denver_touch {
    uint16_t x;
    uint16_t y;
    bool down;
    bool back;
};

struct DenverStepDiag {
    uint32_t step_count;
    uint32_t last_total_ms;
    uint32_t max_total_ms;
    uint32_t last_parts[8];
    uint32_t max_parts[8];
    uint32_t sub_indev_read_ms;
    uint32_t sub_frame_begin_ms;
    uint32_t sub_frame_strip_ms;
    uint32_t sub_frame_present_ms;
    uint32_t sub_frame_audio_ms;
    uint32_t sub_render_ms;
    uint32_t sub_style_root_ms;
    uint32_t sub_status_bar_ms;
    uint32_t sub_batt_get_ms;
    uint32_t sub_rtc_read_ms;
    uint32_t refresh_ms;
    uint32_t refresh_buffer_bytes;
    uint32_t refresh_strips;
    uint32_t layout_audio_ms;
};
extern volatile struct DenverStepDiag denver_step_diag;

uint32_t denver_ticks(void);
static inline uint32_t denver_ticks_ms(void) { return denver_ticks(); }
void *denver_alloc(uint32_t bytes, uint32_t alignment);
void denver_free(void *pointer);
uint32_t denver_heap_largest_free(void);
void denver_idle_tick(void);
void denver_idle_ms(uint32_t ms);
int denver_volume_button(bool poll_stock_keys);
int denver_power_button(bool poll_stock_keys);
void denver_request_power_off(void);
void denver_screen_set_blanked(bool blanked);
bool denver_screen_is_blanked(void);
struct denver_touch denver_touch_read(void);
uint32_t denver_touch_last_interaction_ms(void);
void denver_touch_reset_inactivity(void);
bool denver_touch_is_pressed(void);
uint8_t denver_battery_level(void);
bool denver_poll_usb_host(void);
bool denver_rtc_set(uint16_t year, uint8_t month, uint8_t day, uint8_t hour, uint8_t minute, uint8_t second);
bool denver_rtc_now(uint16_t *year, uint8_t *month, uint8_t *day, uint8_t *hour, uint8_t *minute);
bool denver_lcd_set_backlight(uint8_t percent);
uint8_t *denver_frame_begin(const uint8_t *previous, bool full_redraw);
bool denver_frame_rect(uint8_t *frame, const uint16_t *rgb565, unsigned x, unsigned y,
                       unsigned width, unsigned height, unsigned stride_pixels);
void denver_frame_present(uint8_t *frame);
bool denver_write_diagnostic_log(void);
uint32_t denver_get_diagnostic_text(char *out, uint32_t capacity);
void denver_log_event(const char *tag, const char *detail, bool flush_now);

#ifdef __cplusplus
}
#endif

#endif

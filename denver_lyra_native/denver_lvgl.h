#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

struct DenverDisplayTrace {
    uint32_t pointer_presses;
    uint32_t submitted_frames;
    uint32_t failed_frames;
    uint32_t last_buffer;
    int32_t last_bad_area[4];
};
extern volatile struct DenverDisplayTrace denver_display_trace;
extern uint32_t denver_full_redraws;
extern uint32_t denver_frame_acquire_max_ms;
extern uint32_t denver_frame_present_max_ms;

#ifdef __cplusplus
}
#endif

// The app owns lv_init(), lv_deinit(), and the Lyra service lifetime.
bool denver_lvgl_reserve_buffer();
lv_display_t *denver_lvgl_create_display();
bool denver_lvgl_create_input();
void denver_lvgl_configure_display();
lv_display_t *denver_lvgl_attach();
void denver_lvgl_detach();
void denver_lvgl_abandon();
void denver_lvgl_enable_manual_input();
void denver_lvgl_service();
void denver_lvgl_dispatch_swipe();
void denver_lvgl_wake();
void denver_lvgl_set_blanked(bool blanked);
void denver_lvgl_request_exit();

// Call from the Lyra event loop. True means stop services and return from the
// game callback so Denver's stock launcher restores its main menu.
bool denver_lvgl_exit_requested();

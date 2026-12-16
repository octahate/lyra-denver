#include "denver_lvgl.h"
#include "denver_audio.h"
#include "denver_board.h"
#include "lyra_gui_navigation.h"
#include "lyra_denver_audio.h"
#include "src/themes/lv_theme_private.h"

extern "C" {
volatile struct DenverDisplayTrace denver_display_trace;
uint32_t denver_full_redraws;
uint32_t denver_frame_acquire_max_ms;
uint32_t denver_frame_present_max_ms;
}

namespace {
constexpr uint32_t strip_unit = LYRA_WIDTH * 2 * sizeof(uint16_t);
constexpr uint32_t max_refresh_units = 12;

lv_display_t *display;
lv_indev_t *pointer;
void *strip_buffer;
uint32_t strip_bytes;
uint8_t *draw_frame;
const uint8_t *previous_frame;
bool frame_failed;
bool retry_frame;
bool full_area_pending;
bool full_redraw;
bool back_pressed;
bool exit_pending;
bool ui_exit_requested;
bool back_releasing;
uint32_t back_release_tick;
void *refresh_buffer;
uint32_t refresh_started;
int pending_swipe = -1;
bool swipe_active;
bool native_scroll;
bool swipe_blocked;

void release_draw_frame()
{
    if (draw_frame) {
        denver_frame_present(draw_frame);
        draw_frame = nullptr;
        full_area_pending = true;
    }
    frame_failed = false;
}

void refresh_begin(lv_event_t *event)
{
    lyra_denver_audio_poll();
    if (denver_screen_is_blanked()) return;
    full_redraw = full_area_pending;
    full_area_pending = false;
    refresh_started = denver_ticks();
    denver_step_diag.refresh_buffer_bytes = strip_bytes;
    constexpr uint32_t draw_headroom = 8 * 1024;
    if (strip_bytes >= max_refresh_units * strip_unit) return;
    lv_mem_monitor_t memory{};
    lv_mem_monitor(&memory);
    if (memory.free_biggest_size <= draw_headroom) return;
    uint32_t units = (memory.free_biggest_size - draw_headroom) / strip_unit;
    if (units > max_refresh_units) units = max_refresh_units;
    const uint32_t bytes = units * strip_unit;
    if (bytes <= strip_bytes) return;
    refresh_buffer = lv_malloc(bytes);
    if (!refresh_buffer) return;
    auto *current = static_cast<lv_display_t *>(lv_event_get_target(event));
    lv_display_set_buffers(current, refresh_buffer, nullptr, bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
    denver_step_diag.refresh_buffer_bytes = bytes;
}

void refresh_end(lv_event_t *event)
{
    if (refresh_buffer) {
        auto *current = static_cast<lv_display_t *>(lv_event_get_target(event));
        lv_display_set_buffers(current, strip_buffer, nullptr, strip_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
        lv_free(refresh_buffer);
        refresh_buffer = nullptr;
    }
    if (!denver_screen_is_blanked())
        denver_step_diag.refresh_ms += denver_ticks() - refresh_started;
}

void round_area(lv_event_t *event)
{
    auto *area = lv_event_get_invalidated_area(event);
    if (area->x1 < 0) area->x1 = 0;
    if (area->y1 < 0) area->y1 = 0;
    if (area->x2 >= LYRA_WIDTH) area->x2 = LYRA_WIDTH - 1;
    if (area->y2 >= LYRA_HEIGHT) area->y2 = LYRA_HEIGHT - 1;
    // Denver shares a VU pair across each 2x2 group of pixels.
    area->x1 = area->x1 & ~1;
    area->x2 = area->x2 | 1;
    area->y1 = area->y1 & ~1;
    area->y2 = area->y2 | 1;
    if (area->x2 >= LYRA_WIDTH) area->x2 = LYRA_WIDTH - 1;
    if (area->y2 >= LYRA_HEIGHT) area->y2 = LYRA_HEIGHT - 1;
    if (area->x1 == 0 && area->y1 == 0 && area->x2 == LYRA_WIDTH - 1 && area->y2 == LYRA_HEIGHT - 1)
        full_area_pending = true;
}

void flush(lv_display_t *current, const lv_area_t *area, uint8_t *pixels)
{
    if (denver_screen_is_blanked()) {
        release_draw_frame();
        lv_display_flush_ready(current);
        return;
    }
    ++denver_step_diag.refresh_strips;
    uint32_t started = denver_ticks();
    if (!draw_frame && !frame_failed) {
        draw_frame = denver_frame_begin(previous_frame, full_redraw);
        const uint32_t elapsed = denver_ticks() - started;
        denver_step_diag.sub_frame_begin_ms += elapsed;
        if (elapsed > denver_frame_acquire_max_ms) denver_frame_acquire_max_ms = elapsed;
        if (draw_frame && full_redraw) ++denver_full_redraws;
        lyra_denver_audio_poll_during_draw();
        started = denver_ticks();
    }
    const int32_t x1 = area->x1;
    const int32_t y1 = area->y1;
    const int32_t x2 = area->x2;
    const int32_t y2 = area->y2;
    if (x1 >= 0 && y1 >= 0 && x1 < LYRA_WIDTH && y1 < LYRA_HEIGHT && x2 >= x1 && y2 >= y1) {
        const unsigned width = lv_area_get_width(area);
        const unsigned height = lv_area_get_height(area);
        const unsigned stride = lv_draw_buf_width_to_stride(width, LV_COLOR_FORMAT_RGB565) / 2;
        if (!draw_frame ||
            !denver_frame_rect(draw_frame, reinterpret_cast<const uint16_t *>(pixels),
                               x1, y1, width, height, stride)) {
            if (!frame_failed) {
                denver_display_trace.last_bad_area[0] = x1;
                denver_display_trace.last_bad_area[1] = y1;
                denver_display_trace.last_bad_area[2] = x2;
                denver_display_trace.last_bad_area[3] = y2;
            }
            frame_failed = true;
        }
    }
    denver_step_diag.sub_frame_strip_ms += denver_ticks() - started;
    const bool last = lv_display_flush_is_last(current);
    if (last) {
        if (!frame_failed) {
            started = denver_ticks();
            denver_frame_present(draw_frame);
            const uint32_t elapsed = denver_ticks() - started;
            denver_step_diag.sub_frame_present_ms += elapsed;
            if (elapsed > denver_frame_present_max_ms) denver_frame_present_max_ms = elapsed;
            previous_frame = draw_frame;
            retry_frame = false;
            denver_display_trace.last_buffer = reinterpret_cast<uintptr_t>(draw_frame);
            ++denver_display_trace.submitted_frames;
        } else {
            ++denver_display_trace.failed_frames;
            retry_frame = true;
            release_draw_frame();
        }
        draw_frame = nullptr;
        frame_failed = false;
    }
    started = denver_ticks();
    lyra_denver_audio_poll_during_draw();
    denver_step_diag.sub_frame_audio_ms += denver_ticks() - started;
    lv_display_flush_ready(current);
}

void read_pointer(lv_indev_t *indev, lv_indev_data_t *data)
{
    static lv_point_t last_point = {0, 0};
    static lv_point_t swipe_start = {0, 0};
    static uint32_t swipe_start_ms = 0;

    if (denver_screen_is_blanked()) {
        if (swipe_active) {
            swipe_active = false;
            native_scroll = false;
            swipe_blocked = false;
            pending_swipe = -1;
            lv_indev_reset(indev, nullptr);
        }
        data->state = LV_INDEV_STATE_RELEASED;
        data->point = last_point;
        return;
    }

    const auto touch = denver_touch_read();
    data->state = touch.down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    if (touch.down) {
        if (!swipe_active) {
            swipe_start.x = touch.x;
            swipe_start.y = touch.y;
            swipe_start_ms = denver_ticks();
            swipe_active = true;
            native_scroll = false;
            swipe_blocked = lyra_gui_platform_swipe_blocked();
        }
        native_scroll |= lv_indev_get_scroll_obj(indev) != nullptr;
        swipe_blocked |= lyra_gui_platform_swipe_blocked();
        last_point.x = touch.x;
        last_point.y = touch.y;
        ++denver_display_trace.pointer_presses;
        data->point = last_point;
    } else {
        if (swipe_active) {
            swipe_active = false;
            const bool blocked = native_scroll || swipe_blocked || lyra_gui_platform_swipe_blocked();
            const uint32_t dt = denver_ticks() - swipe_start_ms;
            const int dx = (int)last_point.x - (int)swipe_start.x;
            const int dy = (int)last_point.y - (int)swipe_start.y;
            const int abs_dx = dx < 0 ? -dx : dx;
            const int abs_dy = dy < 0 ? -dy : dy;
            if (!blocked && dt >= 40 && dt <= 800 && (abs_dx >= 35 || abs_dy >= 35)) {
                pending_swipe = (abs_dx >= abs_dy) ? (dx < 0 ? 0 : 1) : (dy < 0 ? 2 : 3);
                // Reset the input device so LVGL 9 cancels RELEASED / CLICKED on the pressed widget.
                lv_indev_reset(indev, nullptr);
            }
        }
        data->point = last_point;
    }
}
}  // namespace

void denver_lvgl_dispatch_swipe()
{
    if (pending_swipe != -1) {
        const int dir = pending_swipe;
        pending_swipe = -1;
        lyra_gui_platform_swipe(dir);
    }
}

void denver_lvgl_wake()
{
    if (display) {
        lv_obj_invalidate(lv_display_get_screen_active(display));
    }
}

void denver_lvgl_set_blanked(bool blanked)
{
    if (blanked) {
        swipe_active = false;
        native_scroll = false;
        swipe_blocked = false;
        pending_swipe = -1;
        if (pointer) lv_indev_reset(pointer, nullptr);
        release_draw_frame();
    }
    if (!display) return;
    lv_timer_t *refr = lv_display_get_refr_timer(display);
    if (refr) {
        if (blanked) lv_timer_pause(refr);
        else lv_timer_resume(refr);
    }
    if (!blanked) denver_lvgl_wake();
}

bool denver_lvgl_reserve_buffer()
{
    // Reserve the permanent four-row strip inside the app's LVGL pool.
    // The stock decoder needs its own heap for contiguous allocations.
    strip_bytes = 2 * strip_unit;
    strip_buffer = lv_malloc(strip_bytes);
    return strip_buffer != nullptr;
}

lv_display_t *denver_lvgl_create_display()
{
    display = lv_display_create(LYRA_WIDTH, LYRA_HEIGHT);
    return display;
}

bool denver_lvgl_create_input()
{
    pointer = lv_indev_create();
    return pointer != nullptr;
}

static uint32_t attach_ticks;
static lv_theme_t denver_theme;
static lv_style_t theme_screen;
static lv_style_t theme_cover;
static lv_style_t theme_scrollbar;
static lv_style_t theme_bar;
static lv_style_t theme_knob;
static lv_style_t theme_arc;
static lv_style_t theme_line;
static bool theme_ready;

void denver_theme_apply(lv_theme_t *, lv_obj_t *obj)
{
    if (!lv_obj_get_parent(obj)) {
        lv_obj_add_style(obj, &theme_screen, 0);
        lv_obj_add_style(obj, &theme_scrollbar, LV_PART_SCROLLBAR);
        return;
    }
    if (lv_obj_check_type(obj, &lv_obj_class)) {
        lv_obj_add_style(obj, &theme_cover, 0);
        lv_obj_add_style(obj, &theme_scrollbar, LV_PART_SCROLLBAR);
    } else if (lv_obj_check_type(obj, &lv_button_class)) {
        lv_obj_add_style(obj, &theme_cover, 0);
    } else if (lv_obj_check_type(obj, &lv_bar_class)) {
        lv_obj_add_style(obj, &theme_bar, 0);
        lv_obj_add_style(obj, &theme_bar, LV_PART_INDICATOR);
    } else if (lv_obj_check_type(obj, &lv_slider_class)) {
        lv_obj_add_style(obj, &theme_bar, 0);
        lv_obj_add_style(obj, &theme_bar, LV_PART_INDICATOR);
        lv_obj_add_style(obj, &theme_knob, LV_PART_KNOB);
    } else if (lv_obj_check_type(obj, &lv_arc_class)) {
        lv_obj_add_style(obj, &theme_arc, 0);
        lv_obj_add_style(obj, &theme_arc, LV_PART_INDICATOR);
        lv_obj_add_style(obj, &theme_knob, LV_PART_KNOB);
    } else if (lv_obj_check_type(obj, &lv_spinner_class)) {
        lv_obj_add_style(obj, &theme_arc, 0);
        lv_obj_add_style(obj, &theme_arc, LV_PART_INDICATOR);
    } else if (lv_obj_check_type(obj, &lv_line_class)) {
        lv_obj_add_style(obj, &theme_line, 0);
    }
}

void denver_theme_attach(lv_display_t *disp)
{
    if (!theme_ready) {
        lv_style_init(&theme_screen);
        lv_style_set_bg_opa(&theme_screen, LV_OPA_COVER);
        lv_style_set_text_font(&theme_screen, LV_FONT_DEFAULT);

        lv_style_init(&theme_cover);
        lv_style_set_bg_opa(&theme_cover, LV_OPA_COVER);

        lv_style_init(&theme_scrollbar);
        lv_style_set_bg_opa(&theme_scrollbar, LV_OPA_40);
        lv_style_set_bg_color(&theme_scrollbar, lv_color_hex(0x888888));
        lv_style_set_radius(&theme_scrollbar, LV_RADIUS_CIRCLE);
        lv_style_set_width(&theme_scrollbar, 4);
        lv_style_set_pad_right(&theme_scrollbar, 2);
        lv_style_set_pad_ver(&theme_scrollbar, 4);

        lv_style_init(&theme_bar);
        lv_style_set_bg_opa(&theme_bar, LV_OPA_COVER);
        lv_style_set_radius(&theme_bar, LV_RADIUS_CIRCLE);

        lv_style_init(&theme_knob);
        lv_style_set_bg_opa(&theme_knob, LV_OPA_COVER);
        lv_style_set_radius(&theme_knob, LV_RADIUS_CIRCLE);
        lv_style_set_pad_all(&theme_knob, 4);

        lv_style_init(&theme_arc);
        lv_style_set_arc_width(&theme_arc, 6);
        lv_style_set_arc_rounded(&theme_arc, true);

        lv_style_init(&theme_line);
        lv_style_set_line_width(&theme_line, 1);

        denver_theme = {};
        denver_theme.apply_cb = denver_theme_apply;
        denver_theme.font_small = LV_FONT_DEFAULT;
        denver_theme.font_normal = LV_FONT_DEFAULT;
        denver_theme.font_large = LV_FONT_DEFAULT;
        theme_ready = true;
    }
    denver_theme.disp = disp;
    lv_display_set_theme(disp, &denver_theme);
    lv_obj_t *scr = lv_display_get_screen_active(disp);
    if (scr) denver_theme_apply(&denver_theme, scr);
}

void denver_lvgl_configure_display()
{
    lv_tick_set_cb(denver_ticks_ms);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    denver_theme_attach(display);
    lv_display_set_buffers(display, strip_buffer, nullptr, strip_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_add_event_cb(display, round_area, LV_EVENT_INVALIDATE_AREA, nullptr);
    // Borrow spare LVGL memory only while rendering. Audio keeps its stock heap.
    lv_display_add_event_cb(display, refresh_begin, LV_EVENT_RENDER_START, nullptr);
    lv_display_add_event_cb(display, refresh_end, LV_EVENT_RENDER_READY, nullptr);
    lv_display_set_flush_cb(display, flush);
    lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(pointer, display);
    lv_indev_set_read_cb(pointer, read_pointer);
    back_pressed = true;
    exit_pending = back_releasing = false;
    attach_ticks = denver_ticks();
}

lv_display_t *denver_lvgl_attach()
{
    if (display) return display;
    if (!denver_lvgl_reserve_buffer()) return nullptr;
    if (!denver_lvgl_create_display() || !denver_lvgl_create_input()) {
        denver_lvgl_detach();
        return nullptr;
    }
    denver_lvgl_configure_display();
    return display;
}

void denver_lvgl_detach()
{
    release_draw_frame();
    if (pointer) lv_indev_delete(pointer);
    if (display) lv_display_delete(display);
    if (theme_ready) {
        lv_style_reset(&theme_screen);
        lv_style_reset(&theme_cover);
        lv_style_reset(&theme_scrollbar);
        lv_style_reset(&theme_bar);
        lv_style_reset(&theme_knob);
        lv_style_reset(&theme_arc);
        lv_style_reset(&theme_line);
        theme_ready = false;
    }
    denver_lvgl_abandon();
    pointer = nullptr;
    display = nullptr;
    draw_frame = nullptr;
    previous_frame = nullptr;
    frame_failed = false;
    retry_frame = false;
    full_area_pending = false;
    full_redraw = false;
    back_pressed = false;
    exit_pending = false;
    ui_exit_requested = false;
    swipe_active = false;
    native_scroll = false;
    swipe_blocked = false;
    pending_swipe = -1;
}

void denver_lvgl_enable_manual_input()
{
    if (pointer) lv_indev_set_mode(pointer, LV_INDEV_MODE_EVENT);
}

void denver_lvgl_service()
{
    if (denver_screen_is_blanked()) return;
    if (pointer) {
        const uint32_t started = denver_ticks();
        lv_indev_read(pointer);
        denver_step_diag.sub_indev_read_ms += denver_ticks() - started;
    }
    denver_lvgl_dispatch_swipe();
    if (retry_frame) {
        draw_frame = denver_frame_begin(previous_frame, false);
        if (draw_frame) {
            retry_frame = false;
            lv_obj_invalidate(lv_display_get_screen_active(display));
        }
    }
}

void denver_lvgl_abandon()
{
    if (strip_buffer) lv_free(strip_buffer);
    strip_buffer = nullptr;
}

void denver_lvgl_request_exit()
{
    ui_exit_requested = true;
}

bool denver_lvgl_exit_requested()
{
    if (ui_exit_requested) {
        ui_exit_requested = false;
        return true;
    }
    const auto touch = denver_touch_read();
    const uint32_t now = denver_ticks();
    if (touch.back) {
        back_releasing = false;
        if (!back_pressed && now - attach_ticks >= 500)
            exit_pending = lyra_gui_platform_back();
        back_pressed = true;
        return false;
    }
    if (!back_pressed) return false;
    if (!back_releasing) {
        back_release_tick = now;
        back_releasing = true;
    }
    if (now - back_release_tick < 80) return false;
    back_pressed = back_releasing = false;
    return exit_pending;
}

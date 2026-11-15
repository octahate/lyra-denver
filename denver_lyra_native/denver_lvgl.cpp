#include "denver_lvgl.h"
#include "denver_audio.h"
#include "denver_board.h"
#include "lyra_gui_navigation.h"
#include "lyra_denver_audio.h"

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
bool back_releasing;
uint32_t back_release_tick;
void *refresh_buffer;
uint32_t refresh_started;

void refresh_begin(lv_event_t *event)
{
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
    ++denver_step_diag.refresh_strips;
    uint32_t started = denver_ticks();
    if (!draw_frame && !frame_failed) {
        draw_frame = denver_frame_begin(previous_frame, full_redraw);
        const uint32_t elapsed = denver_ticks() - started;
        denver_step_diag.sub_frame_begin_ms += elapsed;
        if (elapsed > denver_frame_acquire_max_ms) denver_frame_acquire_max_ms = elapsed;
        if (draw_frame && full_redraw) ++denver_full_redraws;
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
        }
        draw_frame = nullptr;
        frame_failed = false;
    } else {
        started = denver_ticks();
        lyra_denver_audio_poll_during_draw();
        denver_step_diag.sub_frame_audio_ms += denver_ticks() - started;
    }
    lv_display_flush_ready(current);
}

static int pending_swipe = -1;

void read_pointer(lv_indev_t *, lv_indev_data_t *data)
{
    const auto touch = denver_touch_read();
    static lv_point_t last_point = {0, 0};
    static lv_point_t swipe_start = {0, 0};
    static uint32_t swipe_start_ms = 0;
    static bool swipe_active = false;
    static bool native_scroll = false;

    data->state = touch.down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    if (touch.down) {
        if (!swipe_active) {
            swipe_start.x = touch.x;
            swipe_start.y = touch.y;
            swipe_start_ms = denver_ticks();
            swipe_active = true;
            native_scroll = false;
        }
        native_scroll |= lv_indev_get_scroll_obj(lv_indev_active()) != nullptr;
        last_point.x = touch.x;
        last_point.y = touch.y;
        ++denver_display_trace.pointer_presses;
        data->point = last_point;
    } else {
        if (swipe_active) {
            swipe_active = false;
            const uint32_t dt = denver_ticks() - swipe_start_ms;
            const int dx = (int)last_point.x - (int)swipe_start.x;
            const int dy = (int)last_point.y - (int)swipe_start.y;
            const int abs_dx = dx < 0 ? -dx : dx;
            const int abs_dy = dy < 0 ? -dy : dy;
            if (!native_scroll && dt >= 40 && dt <= 800 && (abs_dx >= 35 || abs_dy >= 35)) {
                pending_swipe = (abs_dx >= abs_dy) ? (dx < 0 ? 0 : 1) : (dy < 0 ? 2 : 3);
                // Move point offscreen so LVGL cancels button click (generates PRESS_LOST)
                data->point.x = -1;
                data->point.y = -1;
                return;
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

void denver_lvgl_configure_display()
{
    lv_tick_set_cb(denver_ticks_ms);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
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
    if (pointer) lv_indev_delete(pointer);
    if (display) lv_display_delete(display);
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
    pending_swipe = -1;
}

void denver_lvgl_enable_manual_input()
{
    if (pointer) lv_indev_set_mode(pointer, LV_INDEV_MODE_EVENT);
}

void denver_lvgl_service()
{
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

bool denver_lvgl_exit_requested()
{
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

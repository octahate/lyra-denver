#include <cstdint>
#include <cstring>

#include "lvgl.h"

namespace {
constexpr int width = 240;
constexpr int height = 320;
constexpr int play_x = 87;
constexpr int play_y = 246;
constexpr int play_size = 66;
constexpr uint32_t ink = 0xf1f7fc;
constexpr uint32_t muted = 0x9aadc0;
constexpr uint32_t accent = 0x40ddf2;
constexpr uint32_t panel = 0x182636;

alignas(4) uint16_t draw[width * 40];
uint16_t frame[width * height];
lv_display_t *display;
lv_obj_t *transport;
lv_obj_t *state;

void flush(lv_display_t *d, const lv_area_t *area, uint8_t *pixels) {
    const int count = area->x2 - area->x1 + 1;
    for (int y = area->y1; y <= area->y2; ++y) {
        std::memcpy(frame + y * width + area->x1,
                    pixels + (y - area->y1) * count * sizeof(uint16_t),
                    count * sizeof(uint16_t));
    }
    lv_display_flush_ready(d);
}

lv_obj_t *block(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color, int radius) {
    auto *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    return obj;
}

lv_obj_t *label(lv_obj_t *parent, const char *text, int x, int y, uint32_t color) {
    auto *obj = lv_label_create(parent);
    lv_label_set_text(obj, text);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_obj_set_pos(obj, x, y);
    return obj;
}
}

extern "C" bool lyra_portrait_init() {
    lv_init();
    display = lv_display_create(width, height);
    if (!display) return false;
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(display, draw, nullptr, sizeof(draw), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);

    auto *screen = lv_display_get_screen_active(display);
    lv_obj_remove_style_all(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x0c141f), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    label(screen, "LYRA", 16, 12, accent);
    label(screen, "NOW PLAYING", 116, 12, ink);
    block(screen, 16, 37, 208, 1, panel, 0);

    auto *art = block(screen, 16, 49, 208, 117, panel, 12);
    auto *disc = block(art, 64, 18, 80, 80, 0x254459, 40);
    block(disc, 13, 13, 54, 54, 0x305a71, 27);
    block(disc, 27, 27, 26, 26, accent, 13);
    block(disc, 36, 36, 8, 8, 0x0c141f, 4);

    label(screen, "Track 01 - Chime", 16, 179, ink);
    state = label(screen, "Paused", 16, 201, muted);
    block(screen, 16, 229, 208, 5, panel, 3);
    block(screen, 16, 229, 44, 5, accent, 3);

    auto *play = block(screen, play_x, play_y, play_size, play_size, accent, 33);
    transport = label(play, LV_SYMBOL_PLAY, 0, 0, 0x0c141f);
    lv_obj_center(transport);
    return true;
}

extern "C" void lyra_portrait_frame(bool playing, uint16_t *destination) {
    lv_label_set_text(transport, playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    lv_label_set_text(state, playing ? "Playing" : "Paused");
    lv_refr_now(display);
    std::memcpy(destination, frame, sizeof(frame));
}

extern "C" bool lyra_portrait_play_hit(int x, int y) {
    return play_x <= x && x < play_x + play_size && play_y <= y && y < play_y + play_size;
}

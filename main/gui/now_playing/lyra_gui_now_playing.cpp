/*
 * SPDX-FileCopyrightText: 2026 Emotivate Lyra contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "../lyra_gui_internal.h"
#if defined(LYRA_PLATFORM_DENVER)
#include "denver_spectrum.h"
#include "denver_artwork.h"
#include "denver_audio.h"
#include "denver_board.h"
#include <new>
#endif

namespace lyra::gui::internal {

void update_player_progress();
#if defined(LYRA_PLATFORM_DENVER)
bool s_denver_cover_enabled = true;
#endif

namespace {

int s_player_lyrics_width;
int s_player_lyrics_height;
lv_obj_t *s_player_flip_window;
lv_obj_t *s_player_flip_content;
bool s_player_lyrics_visible;
#if defined(LYRA_PLATFORM_DENVER)
size_t s_player_lyrics_track_index;
#else
constexpr size_t kMaximumLyricsRows = 256;
constexpr size_t kPlayerLyricsBytes = lyra::media::kMaxLyricsBytes;
constexpr size_t kLyricsRowsPerTick = 6;
constexpr uint32_t kLyricsRowsTickMs = 10;

struct LyricsRow {
    uint32_t time_ms;
    const char *text;
    lv_obj_t *label;
    bool has_text;
};

struct LyricsLoadRequest {
    uint32_t generation;
    lyra::media::Track track;
    char *buffer;
    lyra::media::LyricsSource source;
    bool loaded;
};

enum class FlipPhase : uint8_t { None, ToOpenEdge, FromOpenEdge, ToCloseEdge, FromCloseEdge };

lv_obj_t *s_player_zeno_overview;
lv_obj_t *s_player_zeno_lyrics_host;
lv_obj_t *s_player_lyrics_scroll;
lv_obj_t *s_player_lyrics_loading_spinner;
lv_timer_t *s_player_lyrics_rows_timer;
lyra::media::Track s_player_lyrics_track{};
lyra::media::Track s_player_pending_lyrics_track{};
int s_player_art_size;
bool s_player_flip_animating;
bool s_player_auto_scrolling;
bool s_player_lyrics_rows_ready;
bool s_player_lyrics_rows_pending;
FlipPhase s_player_flip_phase;
char *s_player_lyrics_buffer;
lyra::media::LyricsSource s_player_lyrics_source;
LyricsRow s_player_lyrics_rows[kMaximumLyricsRows]{};
size_t s_player_lyrics_row_count;
size_t s_player_lyrics_rows_created;
int s_player_lyrics_next_row_y;
int s_player_current_lyric = -1;
int64_t s_player_manual_scroll_until_us;
uint32_t s_player_lyrics_generation;
#endif
bool s_player_seek_preview_active;
bool s_player_seek_preview_release_pending;
uint32_t s_player_seek_preview_position_ms;
uint32_t s_player_seek_preview_duration_ms;
char s_player_seek_preview_path[lyra::audio::kMaxPath];

#if defined(LYRA_PLATFORM_DENVER)
lv_obj_t *s_player_visualizer_container = nullptr;
lv_obj_t *s_player_vis_bars[DENVER_SPECTRUM_BANDS] = {nullptr};
static int s_player_vis_last_h[DENVER_SPECTRUM_BANDS] = {0};
lv_timer_t *s_player_vis_timer = nullptr;
void build_player_visualizer_face();
void visualizer_click_cb(lv_event_t *);
void visualizer_timer_cb(lv_timer_t *);
void open_denver_lyrics();
#endif

void player_art_click_cb(lv_event_t *event);
#if !defined(LYRA_PLATFORM_DENVER)
void player_lyrics_close_cb(lv_event_t *event);
void player_art_flip_exec(void *object, int32_t scale);
void player_art_flip_finished(lv_anim_t *animation);
void start_player_lyrics_load();
void player_lyrics_load_task(void *context);
void player_lyrics_loaded_async_cb(void *context);
void player_lyrics_rows_timer_cb(lv_timer_t *timer);
void start_player_lyrics_rows_timer();
constexpr uint32_t kUntimedLyric = UINT32_MAX;
#endif

bool parse_lrc_timestamp(const char *text, size_t length, size_t *consumed,
                         uint32_t *time_ms)
{
    if (!text || length < 6 || text[0] != '[' || !consumed || !time_ms) return false;
    size_t cursor = 1;
    uint64_t minutes = 0;
    size_t minute_digits = 0;
    while (cursor < length && std::isdigit(static_cast<unsigned char>(text[cursor]))) {
        minutes = std::min<uint64_t>(minutes * 10 + (text[cursor] - '0'), UINT32_MAX);
        ++cursor;
        ++minute_digits;
    }
    if (minute_digits == 0 || cursor >= length || text[cursor++] != ':') return false;
    if (cursor + 2 > length || !std::isdigit(static_cast<unsigned char>(text[cursor])) ||
        !std::isdigit(static_cast<unsigned char>(text[cursor + 1]))) return false;
    const uint32_t seconds = static_cast<uint32_t>((text[cursor] - '0') * 10 +
                                                    (text[cursor + 1] - '0'));
    cursor += 2;
    if (seconds >= 60) return false;
    uint32_t fraction_ms = 0;
    if (cursor < length && (text[cursor] == '.' || text[cursor] == ':')) {
        ++cursor;
        const size_t fraction_start = cursor;
        uint32_t fraction = 0;
        while (cursor < length && std::isdigit(static_cast<unsigned char>(text[cursor])) &&
               cursor - fraction_start < 3) {
            fraction = fraction * 10 + static_cast<uint32_t>(text[cursor] - '0');
            ++cursor;
        }
        const size_t digits = cursor - fraction_start;
        if (digits == 0) return false;
        fraction_ms = digits == 1 ? fraction * 100 : digits == 2 ? fraction * 10 : fraction;
        while (cursor < length && std::isdigit(static_cast<unsigned char>(text[cursor]))) ++cursor;
    }
    if (cursor >= length || text[cursor] != ']') return false;
    *consumed = cursor + 1;
    const uint64_t total = minutes * 60000u + seconds * 1000u + fraction_ms;
    *time_ms = static_cast<uint32_t>(std::min<uint64_t>(total, UINT32_MAX - 1));
    return true;
}

bool parse_lrc_offset(const char *line, int32_t *offset_ms)
{
    if (!line || !offset_ms || std::strncmp(line, "[offset:", 8) != 0) return false;
    const char *value = line + 8;
    char *end = nullptr;
    const long offset = std::strtol(value, &end, 10);
    if (end == value || !end || *end != ']') return false;
    *offset_ms = static_cast<int32_t>(std::clamp<long>(offset, -600000, 600000));
    return true;
}

#if !defined(LYRA_PLATFORM_DENVER)
bool is_lrc_metadata_line(const char *line)
{
    if (!line || line[0] != '[') return false;
    const char *colon = std::strchr(line, ':');
    const char *close = std::strchr(line, ']');
    return colon && close && colon < close;
}

size_t parse_player_lyrics(char *text, bool parse_timestamps)
{
    s_player_lyrics_row_count = 0;
    s_player_current_lyric = -1;
    if (!text || !text[0]) return 0;
    int32_t offset_ms = 0;
    if (std::strlen(text) >= 3 && static_cast<uint8_t>(text[0]) == 0xef && static_cast<uint8_t>(text[1]) == 0xbb &&
        static_cast<uint8_t>(text[2]) == 0xbf) text += 3;
    for (char *ch = text; *ch; ++ch) {
        if (*ch == '\r' && ch[1] != '\n') *ch = '\n';
    }
    if (parse_timestamps) {
        for (const char *line = text; line;) {
            while (*line == ' ' || *line == '\t') ++line;
            if (parse_lrc_offset(line, &offset_ms)) break;
            const char *next = std::strchr(line, '\n');
            line = next ? next + 1 : nullptr;
        }
    }
    char *line = text;
    while (line) {
        char *next = std::strchr(line, '\n');
        if (next) *next++ = '\0';
        while (*line && std::isspace(static_cast<unsigned char>(*line))) ++line;
        size_t line_length = std::strlen(line);
        while (line_length > 0 && std::isspace(static_cast<unsigned char>(line[line_length - 1]))) {
            line[--line_length] = '\0';
        }
        if (!line_length) {
            line = next;
            continue;
        }
        if (parse_timestamps && std::strncmp(line, "[offset:", 8) == 0) {
            line = next;
            continue;
        }

        uint32_t timestamps[16]{};
        size_t timestamp_count = 0;
        size_t cursor = 0;
        while (parse_timestamps && timestamp_count < sizeof(timestamps) / sizeof(timestamps[0])) {
            size_t consumed = 0;
            uint32_t timestamp = 0;
            if (!parse_lrc_timestamp(line + cursor, line_length - cursor,
                                     &consumed, &timestamp)) break;
            timestamps[timestamp_count++] = timestamp;
            cursor += consumed;
        }
        if (timestamp_count > 0) {
            char *lyric_text = line + cursor;
            while (*lyric_text && std::isspace(static_cast<unsigned char>(*lyric_text))) ++lyric_text;
            {
                for (size_t i = 0; i < timestamp_count &&
                     s_player_lyrics_row_count < kMaximumLyricsRows; ++i) {
                    const int64_t adjusted = static_cast<int64_t>(timestamps[i]) - offset_ms;
                    const uint32_t time_ms = static_cast<uint32_t>(std::clamp<int64_t>(
                        adjusted, 0, UINT32_MAX - 1));
                    s_player_lyrics_rows[s_player_lyrics_row_count++] = {time_ms, lyric_text, nullptr, *lyric_text != '\0'};
                }
            }
        } else if (!parse_timestamps || !is_lrc_metadata_line(line)) {
            if (s_player_lyrics_row_count < kMaximumLyricsRows) {
                s_player_lyrics_rows[s_player_lyrics_row_count++] = {
                    kUntimedLyric, line, nullptr, true};
            }
        }
        line = next;
    }
    // A timestamp with no lyric marks an instrumental break. Display timed rows in time order.
    for (size_t i = 1; i < s_player_lyrics_row_count; ++i) {
        const auto row = s_player_lyrics_rows[i];
        size_t j = i;
        while (j && s_player_lyrics_rows[j - 1].time_ms > row.time_ms) {
            s_player_lyrics_rows[j] = s_player_lyrics_rows[j - 1];
            --j;
        }
        s_player_lyrics_rows[j] = row;
    }
    return s_player_lyrics_row_count;
}

void player_lyrics_scroll_begin_cb(lv_event_t *)
{
    if (!s_player_auto_scrolling) {
        s_player_manual_scroll_until_us = esp_timer_get_time() + 3000000;
    }
}

void set_player_lyric_style(LyricsRow &row, bool active)
{
    if (!row.label) return;
#if defined(LYRA_PLATFORM_DENVER)
    lv_obj_set_style_text_color(row.label, active ? kAccent : kTextSecondary, 0);
    lv_obj_set_style_bg_color(row.label, kSurface, 0);
    lv_obj_set_style_bg_opa(row.label, active ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(row.label, kAccentDark, 0);
    lv_obj_set_style_border_width(row.label, active ? 1 : 0, 0);
#else
    lv_obj_set_style_text_color(row.label, active ? kTextPrimary : kTextSecondary, 0);
    lv_obj_set_style_bg_color(row.label, kAccentSurface, 0);
    lv_obj_set_style_bg_opa(row.label, active ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
#endif
}

void update_player_lyrics()
{
    if (!s_player_lyrics_visible || !s_player_lyrics_scroll ||
        !s_player_lyrics_rows_ready || s_player_lyrics_row_count == 0) return;
    const uint32_t position_ms = lyra::audio::status().position_ms;
    int current = -1;
    uint32_t current_time = 0;
    for (size_t i = 0; i < s_player_lyrics_row_count; ++i) {
        const uint32_t time_ms = s_player_lyrics_rows[i].time_ms;
        if (time_ms != kUntimedLyric && time_ms <= position_ms &&
            (current < 0 || time_ms >= current_time)) {
            current = static_cast<int>(i);
            current_time = time_ms;
        }
    }
    if (current == s_player_current_lyric) return;
    if (s_player_current_lyric >= 0 &&
        static_cast<size_t>(s_player_current_lyric) < s_player_lyrics_row_count) {
        set_player_lyric_style(s_player_lyrics_rows[s_player_current_lyric], false);
    }
    s_player_current_lyric = current;
    if (current >= 0) {
        LyricsRow &row = s_player_lyrics_rows[current];
        if (row.has_text) set_player_lyric_style(row, true);
        if (esp_timer_get_time() >= s_player_manual_scroll_until_us && row.label) {
            s_player_auto_scrolling = true;
            lv_obj_scroll_to_view(row.label, LV_ANIM_OFF);
            s_player_auto_scrolling = false;
        }
    }
}

#endif

#if defined(LYRA_PLATFORM_DENVER)
void visualizer_timer_cb(lv_timer_t *)
{
    if (!s_spectrum_enabled || !s_player_visualizer_container || !lv_obj_is_valid(s_player_visualizer_container)) {
        if (s_player_vis_timer) {
            lv_timer_delete(s_player_vis_timer);
            s_player_vis_timer = nullptr;
        }
        denver_spectrum_set_active(false);
        return;
    }

    // When the user touches or interacts with the screen, yield 100% CPU to the UI for silky responsiveness
    if (denver_touch_is_pressed() || (denver_ticks() - denver_touch_last_interaction_ms() < 250)) {
        return;
    }

    const bool is_playing = lyra::audio::status().playing && !lyra::audio::status().paused;
    if (!is_playing) {
        for (size_t i = 0; i < DENVER_SPECTRUM_BANDS; ++i) {
            if (s_player_vis_bars[i] && s_player_vis_last_h[i] > 6) {
                s_player_vis_last_h[i] = 6;
                lv_obj_set_height(s_player_vis_bars[i], 6);
                lv_obj_set_y(s_player_vis_bars[i], s_player_lyrics_height - 16);
            }
        }
        return;
    }

    uint8_t bands[DENVER_SPECTRUM_BANDS] = {0};
    denver_spectrum_get_bands(bands, nullptr, DENVER_SPECTRUM_BANDS);

    const int kBaseY = s_player_lyrics_height - 10;
    const int kMaxBarHeight = std::min(150, kBaseY);

    for (size_t i = 0; i < DENVER_SPECTRUM_BANDS; ++i) {
        if (!s_player_vis_bars[i]) continue;
        int h = (bands[i] * kMaxBarHeight) / 100;
        if (h < 6) h = 6;
        if (std::abs(h - s_player_vis_last_h[i]) >= 8) {
            s_player_vis_last_h[i] = h;
            lv_obj_set_height(s_player_vis_bars[i], h);
            lv_obj_set_y(s_player_vis_bars[i], kBaseY - h);
        }
    }
}

void visualizer_click_cb(lv_event_t *)
{
    player_art_click_cb(nullptr);
}

void build_player_visualizer_face()
{
    lv_obj_t *window = s_player_flip_window;
    if (!window) return;
    if (s_player_flip_content) {
        lv_obj_remove_event_cb(s_player_flip_content, player_art_click_cb);
    }
    if (s_player_vis_timer) {
        lv_timer_delete(s_player_vis_timer);
        s_player_vis_timer = nullptr;
    }
    s_player_lyrics_visible = false;
    lv_obj_remove_event_cb(window, player_art_click_cb);
    lv_obj_clear_flag(window, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clean(window);
    lv_obj_set_style_bg_opa(window, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(window, 0, 0);

    s_player_flip_content = make_box(window, 0, 0, s_player_lyrics_width, s_player_lyrics_height, kBackground, 0);
    lv_obj_set_style_bg_opa(s_player_flip_content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_player_flip_content, 0, 0);
    s_player_visualizer_container = s_player_flip_content;

    if (!s_spectrum_enabled) {
        denver_spectrum_set_active(false);
        lv_obj_add_flag(s_player_flip_content, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_player_flip_content, visualizer_click_cb, LV_EVENT_CLICKED, nullptr);
        const int cover_height = std::min(168, s_player_lyrics_height);
        const int cover_width = cover_height * 8 / 9;
        auto *cover = make_box(s_player_flip_content,
                               (s_player_lyrics_width - cover_width) / 2,
                               (s_player_lyrics_height - cover_height) / 2,
                               cover_width, cover_height, kArtworkSurface, 0);
        if (!cover) return;
        lv_obj_clear_flag(cover, LV_OBJ_FLAG_CLICKABLE);
        lyra::media::Track track{};
        if (lyra::media::track_at(s_player_lyrics_track_index, &track)) {
            make_artwork_contents(cover, cover_width, cover_height, track, 0, true);
        } else {
            make_artwork_placeholder(cover, cover_width, cover_height);
        }
        return;
    }

    constexpr int kBarWidth = 26;
    constexpr int kGap = 8;
    constexpr int kTotalWidth = DENVER_SPECTRUM_BANDS * kBarWidth + (DENVER_SPECTRUM_BANDS - 1) * kGap;
    const int start_x = (s_player_lyrics_width - kTotalWidth) / 2;
    const int kBaseY = s_player_lyrics_height - 10;

    for (size_t i = 0; i < DENVER_SPECTRUM_BANDS; ++i) {
        s_player_vis_last_h[i] = 6;
        const int bx = start_x + (int)i * (kBarWidth + kGap);
        lv_obj_t *bar = lv_obj_create(s_player_flip_content);
        lv_obj_set_pos(bar, bx, kBaseY - 6);
        lv_obj_set_size(bar, kBarWidth, 6);
        lv_obj_set_style_bg_color(bar, kAccent, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_set_style_radius(bar, 6, 0);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);
        s_player_vis_bars[i] = bar;
    }

    denver_spectrum_set_active(true);
    lv_obj_add_flag(s_player_flip_content, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_player_flip_content, visualizer_click_cb, LV_EVENT_CLICKED, nullptr);
    s_player_vis_timer = lv_timer_create(visualizer_timer_cb, 160, nullptr);
}
#endif

#if defined(LYRA_PLATFORM_DENVER)
constexpr unsigned kDenverLyricLines = 128;
struct DenverLyrics {
    lv_obj_t *label;
    lv_timer_t *load;
    unsigned count;
    int shown = -2;
    int page;
    bool timed;
    struct Line { uint32_t time; const char *text; } lines[kDenverLyricLines];
    char text[4097];
};
DenverLyrics *s_denver_lyrics;

void update_player_lyrics()
{
    auto *panel = s_denver_lyrics;
    if (!panel || !panel->count) return;
    int index = panel->page;
    if (panel->timed) {
        const uint32_t position = lyra::audio::status().position_ms;
        auto *end = panel->lines + panel->count;
        const auto *next = std::upper_bound(panel->lines, end, position,
            [](uint32_t time, const DenverLyrics::Line &line) { return time < line.time; });
        index = static_cast<int>(next - panel->lines) - 1;
    }
    if (index == panel->shown) return;
    panel->shown = index;
    lv_label_set_text_static(panel->label, index < 0 ? "" : panel->lines[index].text);
}

void parse_denver_lyrics(DenverLyrics &panel, bool allow_timestamps)
{
    int32_t offset = 0;
    for (char *p = panel.text; *p; ++p) {
        if (*p == '\r' && p[1] != '\n') *p = '\n';
    }
    char *first_line = panel.text;
    if (!std::strncmp(first_line, "\xef\xbb\xbf", 3)) first_line += 3;
    for (char *line = first_line; line;) {
        char *next = std::strchr(line, '\n');
        if (next) *next++ = '\0';
        while (*line == ' ' || *line == '\t') ++line;
        size_t length = std::strlen(line);
        while (length && (line[length - 1] == '\r' || line[length - 1] == ' '))
            line[--length] = '\0';
        if (allow_timestamps && !parse_lrc_offset(line, &offset)) {
            size_t cursor = 0, used;
            uint32_t time;
            const unsigned first = panel.count;
            while (panel.count < kDenverLyricLines &&
                   parse_lrc_timestamp(line + cursor, length - cursor, &used, &time)) {
                panel.lines[panel.count++] = {time, nullptr};
                cursor += used;
            }
            if (panel.count > first) {
                panel.timed = true;
                while (line[cursor] == ' ' || line[cursor] == '\t') ++cursor;
                for (unsigned i = first; i < panel.count; ++i)
                    panel.lines[i].text = line + cursor;
            } else if (panel.count < kDenverLyricLines && length && line[0] != '[') {
                panel.lines[panel.count++] = {UINT32_MAX, line};
            }
        } else if (!allow_timestamps && panel.count < kDenverLyricLines && length) {
            panel.lines[panel.count++] = {UINT32_MAX, line};
        }
        line = next;
    }
    if (!panel.timed) return;
    unsigned count = 0;
    for (unsigned i = 0; i < panel.count; ++i) {
        auto line = panel.lines[i];
        if (line.time == UINT32_MAX) continue;
        const auto time = static_cast<int64_t>(line.time) - offset;
        line.time = static_cast<uint32_t>(std::clamp<int64_t>(time, 0, UINT32_MAX - 1));
        unsigned pos = count++;
        while (pos && panel.lines[pos - 1].time > line.time) {
            panel.lines[pos] = panel.lines[pos - 1];
            --pos;
        }
        panel.lines[pos] = line;
    }
    panel.count = count;
}

void add_plain_lyrics_controls(lv_obj_t *window)
{
    for (int direction = -1; direction <= 1; direction += 2) {
        const int x = direction < 0 ? 8 : s_player_lyrics_width - 42;
        auto *button = make_button(window, x, s_player_lyrics_height - 36, 34, 34, kSurface, 6);
        if (!button) continue;
        auto *icon = make_label(button, direction < 0 ? LV_SYMBOL_LEFT : LV_SYMBOL_RIGHT, kTextPrimary);
        if (icon) lv_obj_center(icon);
        lv_obj_add_event_cb(button, [](lv_event_t *event) {
            player_toggle_lyrics(lv_event_get_user_data(event) ? 2 : 3);
        }, LV_EVENT_CLICKED, direction > 0 ? button : nullptr);
    }
}

void open_denver_lyrics()
{
    auto *window = s_player_flip_window;
    if (!window) return;
    if (s_player_vis_timer) {
        lv_timer_delete(s_player_vis_timer);
        s_player_vis_timer = nullptr;
    }
    denver_spectrum_set_active(false);
    s_player_visualizer_container = nullptr;
    lv_obj_clean(window);
    s_player_flip_content = nullptr;
    s_player_lyrics_visible = true;
    lv_obj_add_flag(window, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_event_cb(window, player_art_click_cb);
    lv_obj_add_event_cb(window, player_art_click_cb, LV_EVENT_CLICKED, nullptr);

    auto *label = make_label(window, tr(lyra::i18n::StringId::NoLyricsFound), kTextPrimary);
    if (!label) return;
    lv_obj_set_width(label, s_player_lyrics_width - 24);
    lv_obj_set_height(label, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(label, denver_scale_y(s_player_lyrics_height - 12), 0);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_center(label);
    auto *panel = static_cast<DenverLyrics *>(lv_malloc(sizeof(DenverLyrics)));
    if (!panel) return;
    new (panel) DenverLyrics{};
    panel->label = label;
    if (!lv_obj_add_event_cb(label, [](lv_event_t *event) {
            auto *old = static_cast<DenverLyrics *>(lv_event_get_user_data(event));
            if (old->load) lv_timer_delete(old->load);
            if (s_denver_lyrics == old) s_denver_lyrics = nullptr;
            lv_free(old);
        }, LV_EVENT_DELETE, panel)) {
        lv_free(panel);
        return;
    }
    s_denver_lyrics = panel;
    panel->load = lv_timer_create([](lv_timer_t *timer) {
        auto &lyrics = *static_cast<DenverLyrics *>(lv_timer_get_user_data(timer));
        lyrics.load = nullptr;
        lv_timer_delete(timer);
        lyra::media::Track track{};
        lyra::media::LyricsSource source{};
        if (!lyra::media::track_at(s_player_lyrics_track_index, &track) ||
            !lyra::media::load_lyrics(track, lyrics.text, sizeof(lyrics.text), &source)) return;
        parse_denver_lyrics(lyrics, source != lyra::media::LyricsSource::Text);
        if (!lyrics.timed && lyrics.count > 1) {
            lv_obj_set_style_max_height(lyrics.label, denver_scale_y(s_player_lyrics_height - 72), 0);
            add_plain_lyrics_controls(lv_obj_get_parent(lyrics.label));
        }
        update_player_lyrics();
    }, 20, panel);
}
#else
void build_player_lyrics_face()
{
    lv_obj_t *window = is_zeno_theme() ? s_player_zeno_lyrics_host : s_player_flip_window;
    if (!window) return;
    if (s_player_flip_content && !is_zeno_theme()) {
        lv_obj_remove_event_cb(s_player_flip_content, player_art_click_cb);
    }
    lv_obj_clean(window);
    lv_obj_set_style_bg_color(window, kArtworkSurface, 0);
    lv_obj_set_style_bg_opa(window, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(window, 0, 0);
    lv_obj_set_style_radius(window, s_neon_hud ? 0 : 13, 0);
    lv_obj_set_style_pad_all(window, 0, 0);
    lv_obj_clear_flag(window, LV_OBJ_FLAG_SCROLLABLE);
    s_player_flip_content = make_box(window, 0, 0, s_player_lyrics_width,
                                     s_player_lyrics_height, kArtworkSurface, 13);
    lv_obj_set_style_border_width(s_player_flip_content, 0, 0);

    lv_obj_t *title = make_label(s_player_flip_content,
                                 tr(lyra::i18n::StringId::Lyrics), kTextPrimary);
    lv_obj_set_width(title, s_player_lyrics_width - 62);
    lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_pos(title, 12, 10);
    lv_obj_t *close = make_button(s_player_flip_content, s_player_lyrics_width - 42, 4, 36, 36,
                                  kSurfaceRaised, 18);
    lv_obj_t *close_icon = make_label(close, LV_SYMBOL_CLOSE, kTextPrimary);
    lv_obj_center(close_icon);
    lv_obj_add_event_cb(close, player_lyrics_close_cb, LV_EVENT_CLICKED, nullptr);

    const int scroll_width = s_player_lyrics_width - 16;
    const int scroll_height = s_player_lyrics_height - 50;
    const int scroll_top = 42;
    lv_obj_t *scroll = lv_obj_create(s_player_flip_content);
    lv_obj_set_pos(scroll, (s_player_lyrics_width - scroll_width) / 2, scroll_top);
    lv_obj_set_size(scroll, scroll_width, scroll_height);
    lv_obj_set_style_bg_opa(scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(scroll, 0, 0);
    lv_obj_set_style_pad_all(scroll, 0, 0);
    lv_obj_set_style_radius(scroll, s_neon_hud ? 0 : 6, 0);
    lv_obj_add_flag(scroll, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(scroll, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_set_scroll_dir(scroll, LV_DIR_VER);
    lv_obj_clear_flag(scroll, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_CHAIN_HOR));
    lv_obj_set_scrollbar_mode(scroll, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(scroll, player_lyrics_scroll_begin_cb,
                        LV_EVENT_SCROLL_BEGIN, nullptr);
    s_player_lyrics_scroll = scroll;
    s_player_lyrics_loading_spinner = lv_spinner_create(scroll);
    lv_obj_set_size(s_player_lyrics_loading_spinner, 34, 34);
    lv_obj_center(s_player_lyrics_loading_spinner);
    lv_spinner_set_anim_params(s_player_lyrics_loading_spinner, 900, 250);
    lv_obj_set_style_arc_color(s_player_lyrics_loading_spinner, kDivider, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_player_lyrics_loading_spinner, kAccent, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_player_lyrics_loading_spinner, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_player_lyrics_loading_spinner, 4, LV_PART_INDICATOR);
    s_player_lyrics_source = lyra::media::LyricsSource::None;
    s_player_lyrics_row_count = 0;
    s_player_lyrics_rows_created = 0;
    s_player_lyrics_rows_ready = false;
    s_player_lyrics_rows_pending = false;
    s_player_lyrics_next_row_y = 2;
    s_player_current_lyric = -1;
    s_player_lyrics_visible = true;
    s_player_manual_scroll_until_us = 0;
    if (!is_zeno_theme()) {
        player_art_flip_exec(window, 0);
    }
}

void free_player_lyrics_buffer()
{
    if (!s_player_lyrics_buffer) return;
    heap_caps_free(s_player_lyrics_buffer);
    s_player_lyrics_buffer = nullptr;
}

void stop_player_lyrics_rows_timer()
{
    if (!s_player_lyrics_rows_timer) return;
    lv_timer_delete(s_player_lyrics_rows_timer);
    s_player_lyrics_rows_timer = nullptr;
}

void free_lyrics_load_request(LyricsLoadRequest *request)
{
    if (!request) return;
    if (request->buffer) heap_caps_free(request->buffer);
    heap_caps_free(request);
}

void remove_player_lyrics_spinner()
{
    if (!s_player_lyrics_loading_spinner) return;
    lv_obj_delete(s_player_lyrics_loading_spinner);
    s_player_lyrics_loading_spinner = nullptr;
}

void show_player_no_lyrics()
{
    remove_player_lyrics_spinner();
    free_player_lyrics_buffer();
    s_player_lyrics_row_count = 0;
    s_player_lyrics_rows_created = 0;
    s_player_lyrics_rows_ready = true;
    if (!s_player_lyrics_scroll) return;
    lv_obj_t *plain = make_label(s_player_lyrics_scroll,
                                 tr(lyra::i18n::StringId::NoLyricsFound),
                                 kTextSecondary);
    lv_obj_set_width(plain, s_player_lyrics_width - 32);
    lv_label_set_long_mode(plain, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(plain, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(plain);
}

void player_lyrics_rows_timer_cb(lv_timer_t *timer)
{
    if (s_player_lyrics_rows_timer != timer) return;
    if (!s_player_lyrics_visible || !s_player_lyrics_scroll) {
        stop_player_lyrics_rows_timer();
        return;
    }

    const int row_width = s_player_lyrics_width - 32;
    const int row_x = 4;
    size_t created_this_tick = 0;
    while (s_player_lyrics_rows_created < s_player_lyrics_row_count &&
           created_this_tick < kLyricsRowsPerTick) {
        const size_t index = s_player_lyrics_rows_created;
        const char *text = s_player_lyrics_rows[index].text;
        lv_obj_t *row = make_label(s_player_lyrics_scroll, text ? text : "",
                                   kTextSecondary);
        if (!row) {
            stop_player_lyrics_rows_timer();
            free_player_lyrics_buffer();
            s_player_lyrics_row_count = s_player_lyrics_rows_created;
            s_player_lyrics_rows_ready = true;
            return;
        }
        lv_obj_set_width(row, row_width);
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_label_set_long_mode(row, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_align(row, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_radius(row, s_neon_hud ? 0 : 6, 0);
        lv_obj_set_style_pad_hor(row, 2, 0);
        lv_obj_set_style_pad_ver(row, 4, 0);
        lv_obj_set_pos(row, row_x, s_player_lyrics_next_row_y);
        lv_obj_update_layout(row);
        int row_height = lv_obj_get_height(row);
        if (row_height < 30) {
            row_height = 30;
            lv_obj_set_height(row, row_height);
        }
        s_player_lyrics_next_row_y += row_height + 4;
        s_player_lyrics_rows[index].label = row;
        ++s_player_lyrics_rows_created;
        ++created_this_tick;
    }

    if (s_player_lyrics_rows_created < s_player_lyrics_row_count) return;

    lv_obj_update_layout(s_player_lyrics_scroll);
    s_player_lyrics_rows_ready = true;
    stop_player_lyrics_rows_timer();
    free_player_lyrics_buffer();
    update_player_lyrics();
}

void player_lyrics_loaded_async_cb(void *context)
{
    auto *request = static_cast<LyricsLoadRequest *>(context);
    if (!request) return;
    if (request->generation != s_player_lyrics_generation ||
        !s_player_lyrics_visible || !s_player_lyrics_scroll) {
        free_lyrics_load_request(request);
        return;
    }

    s_player_lyrics_source = request->loaded ? request->source :
        lyra::media::LyricsSource::None;
    s_player_lyrics_buffer = request->buffer;
    request->buffer = nullptr;
    free_lyrics_load_request(request);

    const bool parse_timestamps = s_player_lyrics_source == lyra::media::LyricsSource::Lrc ||
                                  s_player_lyrics_source == lyra::media::LyricsSource::Embedded;
    const size_t row_count = s_player_lyrics_buffer ?
        parse_player_lyrics(s_player_lyrics_buffer, parse_timestamps) : 0;
    if (s_player_lyrics_source == lyra::media::LyricsSource::None || row_count == 0) {
        show_player_no_lyrics();
        return;
    }

    s_player_lyrics_rows_created = 0;
    s_player_lyrics_next_row_y = 2;
    s_player_lyrics_rows_ready = false;
    if (s_player_flip_animating && s_player_flip_phase == FlipPhase::FromOpenEdge) {
        s_player_lyrics_rows_pending = true;
    } else {
        start_player_lyrics_rows_timer();
    }
}

void start_player_lyrics_rows_timer()
{
    if (!s_player_lyrics_visible || s_player_lyrics_row_count == 0 ||
        s_player_lyrics_rows_ready || s_player_lyrics_rows_timer) return;
    s_player_lyrics_rows_pending = false;
    remove_player_lyrics_spinner();
    s_player_lyrics_rows_timer = lv_timer_create(player_lyrics_rows_timer_cb,
                                                  kLyricsRowsTickMs, nullptr);
    if (!s_player_lyrics_rows_timer) show_player_no_lyrics();
}

void player_lyrics_load_task(void *context)
{
    auto *request = static_cast<LyricsLoadRequest *>(context);
    if (!request) {
        vTaskDelete(nullptr);
        return;
    }
    request->loaded = lyra::media::load_lyrics(request->track, request->buffer,
                                               lyra::media::kMaxLyricsBytes + 1,
                                               &request->source);
    if (lv_async_call(player_lyrics_loaded_async_cb, request) != LV_RESULT_OK) {
        free_lyrics_load_request(request);
    }
    vTaskDelete(nullptr);
}

void start_player_lyrics_load()
{
    auto *request = static_cast<LyricsLoadRequest *>(
        heap_caps_calloc(1, sizeof(LyricsLoadRequest), MALLOC_CAP_8BIT));
    if (!request) {
        show_player_no_lyrics();
        return;
    }
    request->generation = s_player_lyrics_generation;
    request->track = s_player_pending_lyrics_track;
    request->source = lyra::media::LyricsSource::None;
    request->buffer = static_cast<char *>(heap_caps_malloc(
        kPlayerLyricsBytes + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!request->buffer) {
        request->buffer = static_cast<char *>(std::malloc(kPlayerLyricsBytes + 1));
    }
    if (!request->buffer) {
        free_lyrics_load_request(request);
        show_player_no_lyrics();
        return;
    }
    request->buffer[0] = '\0';
    if (xTaskCreatePinnedToCore(player_lyrics_load_task, "lyra_lyrics", 8192,
                                request, 1, nullptr, 0) != pdPASS) {
        free_lyrics_load_request(request);
        show_player_no_lyrics();
    }
}

void restore_player_art_face()
{
    lv_obj_t *window = s_player_flip_window;
    if (!window) return;
    stop_player_lyrics_rows_timer();
    remove_player_lyrics_spinner();
    free_player_lyrics_buffer();
    if (s_player_flip_content) {
        lv_obj_remove_event_cb(s_player_flip_content, player_art_click_cb);
    }
    lv_obj_clean(window);
    lv_obj_set_style_bg_color(window, kArtworkSurface, 0);
    lv_obj_set_style_bg_opa(window, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(window, 0, 0);
    lv_obj_set_style_radius(window, s_neon_hud ? 0 : 13, 0);
    lv_obj_set_style_pad_all(window, 0, 0);
    lv_obj_clear_flag(window, LV_OBJ_FLAG_SCROLLABLE);
    s_player_flip_content = make_box(window, 0, 0, s_player_art_size,
                                     s_player_art_size, kArtworkSurface, 13);
    lv_obj_set_style_border_width(s_player_flip_content, 0, 0);
    make_artwork_contents(s_player_flip_content, s_player_art_size, s_player_art_size,
                          s_player_lyrics_track, 13);
    lv_obj_add_event_cb(s_player_flip_content, player_art_click_cb,
                        LV_EVENT_CLICKED, nullptr);
    s_player_lyrics_scroll = nullptr;
    s_player_lyrics_row_count = 0;
    s_player_lyrics_rows_created = 0;
    s_player_lyrics_rows_ready = false;
    s_player_lyrics_rows_pending = false;
    s_player_current_lyric = -1;
    s_player_lyrics_visible = false;
    player_art_flip_exec(window, 0);
}

void player_art_flip_exec(void *object, int32_t width)
{
    lv_obj_t *window = static_cast<lv_obj_t *>(object);
    if (!window || s_player_art_size <= 0) return;
    const int32_t clipped_width = std::clamp<int32_t>(width, 1, s_player_art_size);
    const int32_t offset = (s_player_art_size - clipped_width) / 2;
    lv_obj_set_x(window, offset);
    lv_obj_set_width(window, clipped_width);
    if (s_player_flip_content) lv_obj_set_x(s_player_flip_content, -offset);
}

void start_player_art_flip(FlipPhase phase, int32_t from, int32_t to)
{
    if (!s_player_flip_window) return;
    s_player_flip_phase = phase;
    s_player_flip_animating = true;
    lv_anim_t animation;
    lv_anim_init(&animation);
    lv_anim_set_var(&animation, s_player_flip_window);
    lv_anim_set_values(&animation, from, to);
    lv_anim_set_duration(&animation, 200);
    lv_anim_set_path_cb(&animation, lv_anim_path_ease_in_out);
    lv_anim_set_exec_cb(&animation, player_art_flip_exec);
    lv_anim_set_completed_cb(&animation, player_art_flip_finished);
    lv_anim_start(&animation);
}

void player_art_flip_finished(lv_anim_t *)
{
    switch (s_player_flip_phase) {
        case FlipPhase::ToOpenEdge:
            build_player_lyrics_face();
            s_player_flip_phase = FlipPhase::FromOpenEdge;
            start_player_lyrics_load();
            start_player_art_flip(FlipPhase::FromOpenEdge, 0, s_player_art_size);
            break;
        case FlipPhase::ToCloseEdge:
            restore_player_art_face();
            s_player_flip_phase = FlipPhase::FromCloseEdge;
            start_player_art_flip(FlipPhase::FromCloseEdge, 0, s_player_art_size);
            break;
        case FlipPhase::FromOpenEdge:
            s_player_flip_animating = false;
            s_player_flip_phase = FlipPhase::None;
            if (s_player_lyrics_rows_pending) start_player_lyrics_rows_timer();
            break;
        case FlipPhase::FromCloseEdge:
            s_player_flip_animating = false;
            s_player_flip_phase = FlipPhase::None;
            break;
        case FlipPhase::None:
            s_player_flip_animating = false;
            break;
    }
}

#endif

void player_art_click_cb(lv_event_t *)
{
#if defined(LYRA_PLATFORM_DENVER)
    if (!s_player_flip_window) return;
    if (s_player_lyrics_visible) {
        build_player_visualizer_face();
    } else {
        open_denver_lyrics();
    }
#else
    if (!s_player_flip_window || !s_player_flip_content ||
        s_player_lyrics_visible || s_player_flip_animating) return;
    ++s_player_lyrics_generation;
    s_player_pending_lyrics_track = s_player_lyrics_track;
    if (is_zeno_theme() && s_player_zeno_overview) {
        // Keep the artwork alive behind the panel so closing restores the
        // overview without reloading its cover or recreating the player.
        lv_obj_add_flag(s_player_zeno_overview, LV_OBJ_FLAG_HIDDEN);
        s_player_zeno_lyrics_host = make_box(lv_obj_get_parent(s_player_zeno_overview),
            16, 56, 288, 220, kArtworkSurface, 13);
        s_player_lyrics_width = 288;
        s_player_lyrics_height = 220;
        build_player_lyrics_face();
        start_player_lyrics_load();
        return;
    }
    start_player_art_flip(FlipPhase::ToOpenEdge, s_player_art_size, 0);
#endif
}

#if !defined(LYRA_PLATFORM_DENVER)
void player_lyrics_close_cb(lv_event_t *)
{
    if (!s_player_flip_window || !s_player_lyrics_visible || s_player_flip_animating) return;
    ++s_player_lyrics_generation;
    stop_player_lyrics_rows_timer();
    free_player_lyrics_buffer();
    s_player_lyrics_rows_pending = false;
    if (is_zeno_theme() && s_player_zeno_lyrics_host) {
        remove_player_lyrics_spinner();
        lv_obj_delete(s_player_zeno_lyrics_host);
        s_player_zeno_lyrics_host = nullptr;
        s_player_lyrics_scroll = nullptr;
        s_player_flip_content = lv_obj_get_child(s_player_flip_window, 0);
        s_player_lyrics_visible = false;
        s_player_lyrics_row_count = 0;
        s_player_lyrics_rows_created = 0;
        s_player_lyrics_rows_ready = false;
        s_player_current_lyric = -1;
        s_player_lyrics_source = lyra::media::LyricsSource::None;
        s_player_lyrics_width = s_player_lyrics_height = s_player_art_size;
        lv_obj_remove_flag(s_player_zeno_overview, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    s_player_flip_animating = true;
    if (s_player_flip_content) {
        lv_obj_remove_event_cb(s_player_flip_content, player_art_click_cb);
    }
    start_player_art_flip(FlipPhase::ToCloseEdge, s_player_art_size, 0);
}
#endif

} // namespace

void reset_player_lyrics_state()
{
#if defined(LYRA_PLATFORM_DENVER)
    denver_spectrum_set_active(false);
    if (s_player_vis_timer) {
        lv_timer_delete(s_player_vis_timer);
        s_player_vis_timer = nullptr;
    }
    s_player_visualizer_container = nullptr;
    for (size_t i = 0; i < DENVER_SPECTRUM_BANDS; ++i) {
        s_player_vis_bars[i] = nullptr;
        s_player_vis_last_h[i] = 0;
    }
#endif

#if !defined(LYRA_PLATFORM_DENVER)
    ++s_player_lyrics_generation;
    if (s_player_flip_window) lv_anim_delete(s_player_flip_window, nullptr);
    stop_player_lyrics_rows_timer();
    remove_player_lyrics_spinner();
    free_player_lyrics_buffer();
    s_player_zeno_overview = nullptr;
    s_player_zeno_lyrics_host = nullptr;
    s_player_lyrics_scroll = nullptr;
    s_player_lyrics_loading_spinner = nullptr;
    s_player_lyrics_source = lyra::media::LyricsSource::None;
    s_player_lyrics_row_count = 0;
    s_player_lyrics_rows_created = 0;
    s_player_lyrics_rows_ready = false;
    s_player_lyrics_rows_pending = false;
    s_player_current_lyric = -1;
    s_player_manual_scroll_until_us = 0;
    s_player_auto_scrolling = false;
    s_player_flip_animating = false;
    s_player_flip_phase = FlipPhase::None;
#endif
    s_player_lyrics_visible = false;
    s_player_lyrics_width = s_player_lyrics_height = 0;
    s_player_flip_window = nullptr;
    s_player_flip_content = nullptr;
}

void update_player_progress_touch_value(lv_obj_t *touch)
{
    if (!touch || !lv_indev_active()) return;
    lv_area_t area;
    lv_obj_get_coords(touch, &area);
    lv_point_t point;
    lv_indev_get_point(lv_indev_active(), &point);
    const int32_t width = std::max<int32_t>(1, area.x2 - area.x1);
    const int32_t x = std::max<int32_t>(0, std::min<int32_t>(point.x - area.x1, width));
    s_player_progress_drag_value = (x * 1000) / width;
}

void update_player_progress_preview()
{
    const lyra::audio::Status audio_status = lyra::audio::status();
    if (audio_status.duration_ms == 0) return;
    if (s_player_progress_bar) {
        lv_bar_set_value(s_player_progress_bar, s_player_progress_drag_value, LV_ANIM_OFF);
    }
    const uint32_t preview_ms = static_cast<uint32_t>(
        (static_cast<uint64_t>(s_player_progress_drag_value) * audio_status.duration_ms) / 1000u);
    char elapsed[16];
    format_playback_time(preview_ms, false, elapsed, sizeof(elapsed));
    if (s_player_elapsed_label) set_label_text_if_changed(s_player_elapsed_label, elapsed);
}

void player_progress_touch_cb(lv_event_t *event)
{
    const lv_event_code_t code = lv_event_get_code(event);
    lv_obj_t *touch = lv_event_get_current_target_obj(event);
    if (code == LV_EVENT_PRESSED) {
        s_player_progress_dragging = true;
        update_player_progress_touch_value(touch);
        update_player_progress_preview();
        return;
    }

    if (code == LV_EVENT_PRESSING && s_player_progress_dragging) {
        update_player_progress_touch_value(touch);
        update_player_progress_preview();
        return;
    }

    if (code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) return;
    if (!s_player_progress_dragging) return;
    update_player_progress_touch_value(touch);
    const lyra::audio::Status audio_status = lyra::audio::status();
    s_player_progress_dragging = false;
    if (audio_status.duration_ms == 0) return;
    const uint32_t target_ms = static_cast<uint32_t>(
        (static_cast<uint64_t>(s_player_progress_drag_value) * audio_status.duration_ms) / 1000u);
    const esp_err_t seek_ret = lyra::audio::seek(target_ms);
    if (seek_ret != ESP_OK) {
        ESP_LOGW(kTag, "could not seek playback: %s", esp_err_to_name(seek_ret));
    }
    update_player_progress();
}

lv_obj_t *make_player_progress_touch(lv_obj_t *parent, int x, int y, int width, int height)
{
    lv_obj_t *touch = lv_obj_create(parent);
    lv_obj_set_pos(touch, x, y);
    lv_obj_set_size(touch, width, height);
    lv_obj_set_style_bg_opa(touch, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(touch, 0, 0);
    lv_obj_set_style_pad_all(touch, 0, 0);
    lv_obj_add_flag(touch, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(touch, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(touch, player_progress_touch_cb, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(touch, player_progress_touch_cb, LV_EVENT_PRESSING, nullptr);
    lv_obj_add_event_cb(touch, player_progress_touch_cb, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(touch, player_progress_touch_cb, LV_EVENT_PRESS_LOST, nullptr);
    return touch;
}

void update_player_progress()
{
#if !defined(LYRA_PLATFORM_DENVER)
    update_zeno_transport();
    update_aura_transport();
#endif
    update_virtual_transport();
    lyra::audio::Status audio_status = lyra::audio::status();
    const bool ab_mode_changed = update_player_ab_loop(audio_status);
    if (ab_mode_changed && s_view == View::Player) render(View::Player);
    audio_status = lyra::audio::status();
    if (!s_player_progress_bar && !s_player_elapsed_label && !s_player_duration_label) return;
    if (s_player_seek_preview_active && s_player_seek_preview_release_pending) {
        const bool path_changed = std::strcmp(audio_status.path, s_player_seek_preview_path) != 0;
        if (path_changed || audio_status.last_error != ESP_OK || audio_status.duration_ms > 0) {
            s_player_seek_preview_active = false;
            s_player_seek_preview_release_pending = false;
        }
    }
    const uint32_t duration_ms = s_player_seek_preview_active ?
        s_player_seek_preview_duration_ms : audio_status.duration_ms;
    const uint32_t requested_position_ms = s_player_seek_preview_active ?
        s_player_seek_preview_position_ms : audio_status.position_ms;
    const uint32_t position_ms = requested_position_ms;
    if (s_player_progress_dragging) return;
    if (s_player_progress_bar) {
        const int progress = duration_ms > 0 ? static_cast<int>(
            (static_cast<uint64_t>(position_ms) * 1000u) / duration_ms) : 0;
        lv_bar_set_value(s_player_progress_bar, std::min(progress, 1000), LV_ANIM_OFF);
    }
    char elapsed[16];
    char duration[16];
    format_playback_time(position_ms, false, elapsed, sizeof(elapsed));
    format_playback_time(duration_ms, duration_ms == 0, duration, sizeof(duration));
#if defined(LYRA_PLATFORM_DENVER)
    if (duration_ms == 0) {
        const auto diag = denver_mp3_read_diagnostics();
        if (diag.last_start_failure) {
            snprintf(duration, sizeof(duration), "E:%u:%uK",
                     static_cast<unsigned>(diag.last_start_failure),
                     static_cast<unsigned>(denver_heap_largest_free() / 1024));
        } else if (audio_status.last_error != ESP_OK) {
            snprintf(duration, sizeof(duration), "E:P:%uK",
                     static_cast<unsigned>(denver_heap_largest_free() / 1024));
        }
    }
#endif
    if (s_player_elapsed_label) set_label_text_if_changed(s_player_elapsed_label, elapsed);
    if (s_player_duration_label) set_label_text_if_changed(s_player_duration_label, duration);
    update_player_lyrics();
}

void player_quick_seek_cb(lv_event_t *event)
{
    const lyra::audio::Status audio_status = lyra::audio::status();
    if (!audio_status.path[0] || audio_status.duration_ms == 0 ||
        audio_status.last_error != ESP_OK) return;

    constexpr uint32_t kQuickSeekDistanceMs = 30000;
    const uint32_t current_ms = std::min(audio_status.position_ms, audio_status.duration_ms);
    const bool forward = lv_event_get_user_data(event) != nullptr;
    const uint32_t target_ms = forward ? static_cast<uint32_t>(std::min<uint64_t>(
        static_cast<uint64_t>(current_ms) + kQuickSeekDistanceMs,
        audio_status.duration_ms)) :
        (current_ms > kQuickSeekDistanceMs ? current_ms - kQuickSeekDistanceMs : 0);
    const esp_err_t seek_ret = lyra::audio::seek(target_ms);
    if (seek_ret != ESP_OK) {
        ESP_LOGW(kTag, "could not quick seek playback: %s", esp_err_to_name(seek_ret));
    }
    update_player_progress();
}

void make_player_quick_seek_button(lv_obj_t *parent, int x, int y, bool forward)
{
    constexpr int kButtonWidth = 44;
    constexpr int kButtonHeight = 58;
    lv_obj_t *button = make_button(parent, x, y, kButtonWidth, kButtonHeight,
                                   kSurface, 8);

    lv_obj_t *arc = lv_arc_create(button);
    lv_obj_set_size(arc, 24, 24);
    lv_obj_align(arc, LV_ALIGN_TOP_MID, 0, 2);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(arc, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(arc, 0, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 0, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 2, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, kAccent, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_border_width(arc, 0, LV_PART_KNOB);
    lv_obj_clear_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(arc, LV_OBJ_FLAG_SCROLLABLE);
    lv_arc_set_bg_angles(arc, 135, 405);
    lv_arc_set_angles(arc, 135, 405);

    // The arc leaves a lower gap. Point the arrowhead along its clockwise or
    // counter-clockwise tangent to make the direction clear at a glance.
    static const lv_point_precise_t forward_head[] = {{32, 16}, {30, 22}, {36, 20}};
    static const lv_point_precise_t backward_head[] = {{8, 20}, {14, 22}, {12, 16}};
    lv_obj_t *arrowhead = lv_line_create(button);
    lv_obj_set_pos(arrowhead, 0, 0);
    lv_obj_set_size(arrowhead, kButtonWidth, kButtonHeight);
    lv_line_set_points(arrowhead, forward ? forward_head : backward_head, 3);
    lv_obj_set_style_line_width(arrowhead, 2, LV_PART_MAIN);
    lv_obj_set_style_line_color(arrowhead, kAccent, LV_PART_MAIN);
    lv_obj_set_style_line_rounded(arrowhead, true, LV_PART_MAIN);
    lv_obj_clear_flag(arrowhead, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(arrowhead, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *label = make_label(button, tr(forward ?
        lyra::i18n::StringId::QuickSeekForward :
        lyra::i18n::StringId::QuickSeekBackward), kTextPrimary);
    lv_obj_set_width(label, kButtonWidth);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_obj_add_event_cb(button, player_quick_seek_cb, LV_EVENT_CLICKED,
                        forward ? reinterpret_cast<void *>(static_cast<uintptr_t>(1)) : nullptr);
}

void update_player_progress_seek_preview(uint32_t position_ms, uint32_t duration_ms, bool active)
{
    if (!active) {
        const lyra::audio::Status audio_status = lyra::audio::status();
        s_player_seek_preview_release_pending = s_player_seek_preview_active &&
                                                audio_status.duration_ms == 0;
        if (!s_player_seek_preview_release_pending) s_player_seek_preview_active = false;
        update_player_progress();
        return;
    }

    s_player_seek_preview_active = true;
    s_player_seek_preview_release_pending = false;
    s_player_seek_preview_duration_ms = duration_ms;
    s_player_seek_preview_position_ms = std::min(position_ms, duration_ms);
    const lyra::audio::Status audio_status = lyra::audio::status();
    std::strncpy(s_player_seek_preview_path, audio_status.path,
                 sizeof(s_player_seek_preview_path) - 1);
    s_player_seek_preview_path[sizeof(s_player_seek_preview_path) - 1] = '\0';
    if (s_player_progress_dragging) return;
    if (s_player_progress_bar && duration_ms > 0) {
        const int progress = static_cast<int>(
            (static_cast<uint64_t>(s_player_seek_preview_position_ms) * 1000u) / duration_ms);
        lv_bar_set_value(s_player_progress_bar, std::min(progress, 1000), LV_ANIM_OFF);
    }
    char elapsed[16];
    format_playback_time(s_player_seek_preview_position_ms, false, elapsed, sizeof(elapsed));
    if (s_player_elapsed_label) set_label_text_if_changed(s_player_elapsed_label, elapsed);
}

void render_player()
{
    lyra::media::Track track{};
    if (!lyra::media::track_at(s_current_track, &track)) {
        make_header(tr(lyra::i18n::StringId::NowPlaying), View::Menu, true);
        lv_obj_t *empty = make_label(s_screen, tr(lyra::i18n::StringId::NoTrackSelectedAndScan), kTextMuted);
        lv_obj_align(empty, LV_ALIGN_CENTER, 0, -20);
        return;
    }
    const bool zeno = is_zeno_theme();
    const bool aura = is_aura_theme();
    const bool favorite = lyra::media::is_favorite(s_current_track);
    const int body_height = content_height(kStatusHeight);
    lv_obj_t *body = make_box(s_screen, 0, kStatusHeight, 320, body_height, kBackground);
    const size_t queue_count = s_has_active_queue ? playback_queue_count() : 0;
    size_t queue_position = 0;
    const bool queue_position_valid = queue_count > 0 && current_queue_position(&queue_position);
    if (queue_position_valid) {
        char position_text[24];
        format_u32_u32(lyra::i18n::StringId::QueuePosition,
                       static_cast<uint32_t>(queue_position + 1),
                       static_cast<uint32_t>(queue_count),
                       position_text, sizeof(position_text));
        lv_obj_t *position = make_label(body, position_text, kTextSecondary);
        s_player_queue_position_label = position;
        if (zeno) {
            // Zeno has its own heading bar; fit the compact queue position
            // beneath the heading and above the artwork overview.
            lv_obj_set_pos(position, 16, 34);
        } else {
            lv_obj_set_width(position, kScreenWidth);
            lv_obj_set_style_text_align(position, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_align(position, LV_ALIGN_TOP_MID, 0, 0);
        }
    }
    const int art_size = aura ? 196 : zeno ? 140 : (s_show_nav || s_quick_seek ? 224 : 272);
    const int art_x = zeno ? 16 : (kScreenWidth - art_size) / 2;
#if defined(LYRA_PLATFORM_DENVER)
    const int controls_y = body_height - ((zeno || aura) ? 98 : 54);
#else
    const int controls_y = (zeno || aura) ? 352 : body_height - 54;
#endif
    const int progress_y = aura ? 300 : zeno ? 288 : controls_y - 19;
    const int art_y = 20;
    if (aura) {
        lv_obj_t *menu = make_button(body, 8, 8, 44, 44, kSurface, LV_RADIUS_CIRCLE);
        lv_obj_t *menu_icon = make_label(menu, LV_SYMBOL_BARS, kAccent);
        lv_obj_center(menu_icon);
        add_route(menu, View::Menu);
        lv_obj_t *back = make_button(body, 268, 8, 44, 44, kSurface, LV_RADIUS_CIRCLE);
        lv_obj_t *back_icon = make_label(back, LV_SYMBOL_LEFT, kAccent);
        lv_obj_center(back_icon);
        lv_obj_add_event_cb(back, [](lv_event_t *) { navigate_back(View::Menu); }, LV_EVENT_CLICKED, nullptr);
    }
    if (zeno) {
        lv_obj_t *heading = make_zeno_label(body, tr(lyra::i18n::StringId::NowPlaying));
        lv_obj_set_style_text_color(heading, kAccent, 0);
        make_marquee(heading, 210);
        lv_obj_set_pos(heading, 16, 10);
        lv_obj_t *menu = make_button(body, 232, 8, 36, 36, kBackground, LV_RADIUS_CIRCLE);
        lv_obj_set_style_border_width(menu, 1, 0);
        lv_obj_set_style_border_color(menu, kTextSecondary, 0);
        lv_obj_t *menu_icon = make_label(menu, LV_SYMBOL_BARS, kTextPrimary);
        lv_obj_center(menu_icon);
        add_route(menu, View::Menu);
        lv_obj_t *back = make_button(body, 274, 8, 36, 36, kBackground, LV_RADIUS_CIRCLE);
        lv_obj_set_style_border_width(back, 1, 0);
        lv_obj_set_style_border_color(back, kTextSecondary, 0);
        lv_obj_t *back_icon = make_label(back, LV_SYMBOL_LEFT, kTextPrimary);
        lv_obj_center(back_icon);
        lv_obj_add_event_cb(back, [](lv_event_t *) { navigate_back(View::Menu); }, LV_EVENT_CLICKED, nullptr);
    }
    // Only this theme groups the overview, metadata, favorite and quick-seek
    // buttons, allowing a tap to replace all of them with one lyrics panel.
    lv_obj_t *overview = body;
    if (zeno) {
        overview = make_box(body, 0, 56, kScreenWidth, 226, kBackground);
#if !defined(LYRA_PLATFORM_DENVER)
        s_player_zeno_overview = overview;
#endif
    }
#if defined(LYRA_PLATFORM_DENVER)
    constexpr int kDenverArtW = 304;
    const int art_top = queue_position_valid ? 28 : 8;
    const int art_height = std::max(1, progress_y - 88 - art_top);
    s_player_lyrics_width = kDenverArtW;
    s_player_lyrics_height = art_height;
    s_player_lyrics_track_index = s_current_track;
    lv_obj_t *art_face = make_box(overview, 8, art_top, kDenverArtW, art_height, kBackground, 0);
    lv_obj_set_style_bg_opa(art_face, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(art_face, 0, 0);
    s_player_flip_window = make_box(art_face, 0, 0, kDenverArtW, art_height, kBackground, 0);
    lv_obj_set_style_border_width(s_player_flip_window, 0, 0);
    lv_obj_set_style_bg_opa(s_player_flip_window, LV_OPA_TRANSP, 0);

    build_player_visualizer_face();
#else
    s_player_art_size = art_size;
    s_player_lyrics_width = s_player_lyrics_height = art_size;
    s_player_lyrics_track = track;
    lv_obj_t *art_face = make_box(overview, art_x, art_y, art_size, art_size,
                                  kBackground, 13);
    lv_obj_set_style_bg_opa(art_face, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(art_face, 0, 0);
    s_player_flip_window = make_box(art_face, 0, 0, art_size, art_size,
                                    kArtworkSurface, 13);
    lv_obj_set_style_border_width(s_player_flip_window, 0, 0);
    s_player_flip_content = make_box(s_player_flip_window, 0, 0, art_size, art_size,
                                     kArtworkSurface, 13);
    lv_obj_set_style_border_width(s_player_flip_content, 0, 0);
    make_artwork_contents(s_player_flip_content, art_size, art_size, track, 13);
    lv_obj_add_event_cb(s_player_flip_content, player_art_click_cb,
                        LV_EVENT_CLICKED, nullptr);
#endif

    if (s_quick_seek) {
        constexpr int kQuickSeekButtonWidth = 44;
        constexpr int kQuickSeekButtonHeight = 58;
        const int side_space = zeno ? 32 : (art_x - kQuickSeekButtonWidth) / 2;
        const int button_y = zeno ? 167 : art_y + (art_size - kQuickSeekButtonHeight) / 2;
        make_player_quick_seek_button(overview, side_space, button_y, false);
        make_player_quick_seek_button(overview,
            zeno ? 96 : art_x + art_size + (kScreenWidth - art_x - art_size - kQuickSeekButtonWidth) / 2,
            button_y, true);
    }

    if (is_cute_theme()) {
        // Fit the three 20 px text lines with padding. End before the time
        // labels at progress_y - 8, keeping the progress row outside the card.
        lv_obj_t *metadata = make_box(body, 8, progress_y - 84, 304, 75, kSurface, 12);
        lv_obj_set_style_radius(metadata, 12, 0);
        lv_obj_remove_flag(metadata, LV_OBJ_FLAG_CLICKABLE);
    }
#if defined(LYRA_PLATFORM_DENVER)
    constexpr int kDenverTextW = 280;
    lv_obj_t *title = make_label(overview, track.title, !is_standard_theme() ? kAccent : kTextPrimary);
    s_player_title_label = title;
    lv_obj_set_style_text_font(title, lyra::font::ui(), 0);
    make_marquee(title, kDenverTextW);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 20, progress_y - 79);
    lv_obj_t *artist = make_label(overview, track.artist, kTextSecondary);
    s_player_artist_label = artist;
    make_marquee(artist, kDenverTextW);
    lv_obj_align(artist, LV_ALIGN_TOP_LEFT, 20, progress_y - 56);
    lv_obj_t *album = make_label(overview, track.album, kTextMuted);
    s_player_album_label = album;
    make_marquee(album, kDenverTextW);
    lv_obj_align(album, LV_ALIGN_TOP_LEFT, 20, progress_y - 35);
#else
    lv_obj_t *title = make_label(overview, track.title, !is_standard_theme() ? kAccent : kTextPrimary);
    s_player_title_label = title;
    lv_obj_set_style_text_font(title, lyra::font::ui(), 0);
    if (zeno) lv_obj_set_style_text_color(title, kTextPrimary, 0);
    make_marquee(title, zeno ? 136 : 240);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, zeno ? 172 : 20, zeno ? 20 : progress_y - 79);
    lv_obj_t *artist = make_label(overview, track.artist, kTextSecondary);
    s_player_artist_label = artist;
    make_marquee(artist, zeno ? 136 : 240);
    lv_obj_align(artist, LV_ALIGN_TOP_LEFT, zeno ? 172 : 20, zeno ? 50 : progress_y - 56);
    lv_obj_t *album = make_label(overview, track.album, kTextMuted);
    s_player_album_label = album;
    make_marquee(album, zeno ? 136 : 240);
    lv_obj_align(album, LV_ALIGN_TOP_LEFT, zeno ? 172 : 20, zeno ? 81 : progress_y - 35);
#endif

#if defined(LYRA_PLATFORM_DENVER)
    constexpr int bar_x = 64;
    constexpr int bar_width = 192;
    constexpr int time_x = 12;
#else
    const int bar_x = zeno ? 16 : 56;
    const int bar_width = zeno ? 288 : 208;
    const int time_x = zeno ? 16 : 10;
#endif
    const int time_y = (zeno || aura) ? progress_y + 14 : progress_y - 8;
    lv_obj_t *bar = lv_bar_create(body);
    lv_obj_set_pos(bar, bar_x, progress_y);
    lv_obj_set_size(bar, bar_width, (zeno || aura) ? 8 : 5);
    lv_bar_set_range(bar, 0, 1000);
    lv_bar_set_value(bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(bar, kDivider, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, kAccent, LV_PART_INDICATOR);
    s_player_progress_bar = bar;
    s_player_progress_touch = make_player_progress_touch(body, bar_x,
        progress_y - (zeno ? 6 : 8), bar_width, zeno ? 36 : 21);
    s_player_elapsed_label = make_label(body, "00:00", kTextSecondary);
    lv_obj_set_pos(s_player_elapsed_label, time_x, time_y);
    s_player_duration_label = make_label(body, "--:--", kTextSecondary);
    lv_obj_align(s_player_duration_label, LV_ALIGN_TOP_RIGHT, -time_x, time_y);
    update_player_progress();

    if (zeno) make_zeno_transport(body, controls_y);
    if (aura) make_aura_transport(body, controls_y);
    lv_obj_t *repeat = make_button(body, (zeno || aura) ? 260 : 16, controls_y + ((zeno || aura) ? 0 : 4),
        44, (zeno || aura) ? 44 : 38, kBackground, (zeno || aura) ? LV_RADIUS_CIRCLE : 7);
    if (zeno) {
        lv_obj_set_style_border_width(repeat, 1, 0);
        lv_obj_set_style_border_color(repeat, kDivider, 0);
    }
    const bool repeat_enabled = s_repeat_mode != RepeatMode::Off;
    lv_obj_t *repeat_icon = make_label(repeat, LV_SYMBOL_LOOP,
                                       repeat_enabled ? kAccent : kTextSecondary);
    lv_obj_center(repeat_icon);
    if (s_repeat_mode == RepeatMode::Song) {
        lv_obj_t *repeat_one = make_label(repeat, "1", kAccent);
        lv_obj_align(repeat_one, LV_ALIGN_CENTER, 8, 5);
        lv_obj_clear_flag(repeat_one, LV_OBJ_FLAG_CLICKABLE);
    }
    lv_obj_add_event_cb(repeat, [](lv_event_t *) {
        switch (s_repeat_mode) {
            case RepeatMode::Off: s_repeat_mode = RepeatMode::All; break;
            case RepeatMode::All: s_repeat_mode = RepeatMode::Song; break;
            case RepeatMode::Song: s_repeat_mode = RepeatMode::Off; break;
        }
        if (s_repeat_mode != RepeatMode::Off && lyra::audio::status().eof) {
            s_audio_eof_seen = false;
        }
        render(s_view);
    }, LV_EVENT_CLICKED, nullptr);
#if defined(LYRA_PLATFORM_DENVER)
    const int tools_y = (zeno || aura) ? body_height - 42 : controls_y + 4;
#else
    const int tools_y = (zeno || aura) ? 410 : controls_y + 4;
#endif
    make_player_action_buttons(body, tools_y, favorite);

    lv_obj_t *shuffle = make_button(body, (zeno || aura) ? 16 : 256, controls_y + ((zeno || aura) ? 0 : 4),
        44, (zeno || aura) ? 44 : 38, kBackground, (zeno || aura) ? LV_RADIUS_CIRCLE : 7);
    if (zeno) {
        lv_obj_set_style_border_width(shuffle, 1, 0);
        lv_obj_set_style_border_color(shuffle, kDivider, 0);
    }
    lv_obj_t *shuffle_icon = make_label(shuffle, LV_SYMBOL_SHUFFLE, s_shuffle ? kAccent : kTextSecondary);
    lv_obj_center(shuffle_icon);
    lv_obj_add_event_cb(shuffle, [](lv_event_t *) {
        s_shuffle = !s_shuffle;
        reset_shuffle_queue();
        if (s_shuffle && !build_shuffle_queue()) {
            s_shuffle = false;
            ESP_LOGW(kTag, "could not allocate shuffle queue");
        }
        if (!s_shuffle) s_queue_position_valid = false;
        if (s_shuffle && lyra::audio::status().eof) s_audio_eof_seen = false;
        render(s_view);
    }, LV_EVENT_CLICKED, shuffle_icon);
}

void player_toggle_lyrics(int direction)
{
#if defined(LYRA_PLATFORM_DENVER)
    if (s_denver_lyrics && !s_denver_lyrics->timed && s_denver_lyrics->count) {
        auto &panel = *s_denver_lyrics;
        panel.page = std::clamp(panel.page + (direction == 2 ? 1 : -1), 0,
                                static_cast<int>(panel.count) - 1);
        update_player_lyrics();
        return;
    }
#else
    (void)direction;
#endif
    player_art_click_cb(nullptr);
}

void update_player_track()
{
    if (s_view != View::Player || !s_player_title_label || !s_player_progress_bar) {
        render(View::Player);
        return;
    }

    lyra::media::Track track{};
    if (!lyra::media::track_at(s_current_track, &track)) {
        render(View::Player);
        return;
    }

    // 1. Update text metadata in place
    set_label_text_if_changed(s_player_title_label, track.title);
    set_label_text_if_changed(s_player_artist_label, track.artist);
    set_label_text_if_changed(s_player_album_label, track.album);

    // 2. Update queue position if active
    if (s_player_queue_position_label) {
        const size_t queue_count = s_has_active_queue ? playback_queue_count() : 0;
        size_t queue_position = 0;
        if (queue_count > 0 && current_queue_position(&queue_position)) {
            char position_text[24];
            format_u32_u32(lyra::i18n::StringId::QueuePosition,
                           static_cast<uint32_t>(queue_position + 1),
                           static_cast<uint32_t>(queue_count),
                           position_text, sizeof(position_text));
            set_label_text_if_changed(s_player_queue_position_label, position_text);
        }
    }

    // 3. Reset progress bar and time labels
    if (s_player_progress_bar) {
        lv_bar_set_value(s_player_progress_bar, 0, LV_ANIM_OFF);
    }
    if (s_player_elapsed_label) {
        set_label_text_if_changed(s_player_elapsed_label, "00:00");
    }
    if (s_player_duration_label) {
        char duration[16] = "--:--";
        if (track.duration_ms > 0) {
            format_playback_time(track.duration_ms, false, duration, sizeof(duration));
        }
        set_label_text_if_changed(s_player_duration_label, duration);
    }

    // 4. Update favorite heart button if present
    if (s_player_favorite_heart_icon) {
        const bool favorite = lyra::media::is_favorite(s_current_track);
        set_label_text_if_changed(s_player_favorite_heart_icon,
            favorite ? kHeartFilled : kHeartOutline);
        lv_obj_set_style_text_color(s_player_favorite_heart_icon,
            favorite ? kAccent : kTextPrimary, 0);
    }

    // 5. Lyrics / Visualizer face refresh
#if defined(LYRA_PLATFORM_DENVER)
    s_player_lyrics_track_index = s_current_track;
    if (s_player_lyrics_visible) {
        open_denver_lyrics();
    } else if (s_denver_cover_enabled) {
        build_player_visualizer_face();
    }
#endif
}

} // namespace lyra::gui::internal

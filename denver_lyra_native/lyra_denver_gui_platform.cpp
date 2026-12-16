#include "denver_board.h"
#include "denver_state.h"
#include "lyra_clock.h"
#include "lyra_media.h"
#include "lyra_denver_gui_platform.h"
#include "lyra_gui_settings.h"
#include "lvgl.h"

#include <cstdarg>

// Reuse LVGL's bounded formatter instead of linking a second printf engine.
extern "C" int __wrap_snprintf(char *buffer, size_t size, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    const int length = lv_vsnprintf(buffer, size, format, arguments);
    va_end(arguments);
    return length;
}

const char *esp_err_to_name(esp_err_t error)
{
    switch (error) {
        case ESP_OK: return "ESP_OK";
        case ESP_ERR_NO_MEM: return "ESP_ERR_NO_MEM";
        case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
        case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
        case ESP_ERR_INVALID_SIZE: return "ESP_ERR_INVALID_SIZE";
        case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND";
        case ESP_ERR_NOT_SUPPORTED: return "ESP_ERR_NOT_SUPPORTED";
        case ESP_ERR_TIMEOUT: return "ESP_ERR_TIMEOUT";
        case ESP_ERR_NOT_FINISHED: return "ESP_ERR_NOT_FINISHED";
        default: return "ESP_FAIL";
    }
}

int64_t esp_timer_get_time()
{
    static uint32_t last = denver_ticks();
    static uint64_t elapsed_ms;
    const uint32_t now = denver_ticks();
    elapsed_ms += now - last;
    last = now;
    return static_cast<int64_t>(elapsed_ms * 1000);
}

uint32_t esp_random()
{
    // The GUI uses this for shuffle order, with no security requirement.
    static uint32_t state = denver_ticks() | 1u;
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

esp_err_t lyra_board_display_set_brightness(uint8_t percent)
{
    return denver_lcd_set_backlight(percent) ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
}

namespace lyra::clock {
bool is_using_default_time()
{
    uint16_t y = 0;
    uint8_t m = 0, d = 0, h = 0, min = 0;
    return !denver_rtc_now(&y, &m, &d, &h, &min);
}

DateTime now()
{
    uint16_t rtc_y = 0;
    uint8_t rtc_m = 0, rtc_d = 0, rtc_h = 0, rtc_min = 0;
    if (denver_rtc_now(&rtc_y, &rtc_m, &rtc_d, &rtc_h, &rtc_min)) {
        return {static_cast<int>(rtc_y), static_cast<int>(rtc_m), static_cast<int>(rtc_d),
                static_cast<int>(rtc_h), static_cast<int>(rtc_min)};
    }
    const int64_t total_minutes = esp_timer_get_time() / (60LL * 1000000LL);
    const int minute = static_cast<int>(total_minutes % 60);
    const int hour = static_cast<int>((total_minutes / 60) % 24);
    const int z = 10957 + static_cast<int>(total_minutes / (24 * 60)) + 719468;
    const int era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int y = static_cast<int>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const int d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    const int m = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    if (m <= 2) ++y;
    return {y, m, d, hour, minute};
}

esp_err_t shift_minutes(int) { return ESP_OK; }
esp_err_t set(const DateTime &) { return ESP_OK; }
}  // namespace lyra::clock

namespace lyra::media {
esp_err_t clear_artwork_cache() { return ESP_OK; }
esp_err_t clear_all_databases() { return ESP_OK; }
esp_err_t set_artwork_sd_cache_enabled(bool) { return ESP_OK; }
esp_err_t set_artwork_size(uint16_t) { return ESP_OK; }
SortSetting sort_setting(SortSection) { return {}; }
esp_err_t set_sort_setting(SortSection, SortField, SortDirection) { return ESP_OK; }
}  // namespace lyra::media

namespace lyra::gui::internal {
extern bool s_show_nav;
extern bool s_denver_cover_enabled;
}

namespace lyra::gui_settings {
namespace {
constexpr uint16_t kBitGapless = 1u << 0;
constexpr uint16_t kBitReplayGain = 1u << 1;
constexpr uint16_t kBitQuickSeek = 1u << 2;
constexpr uint16_t kBitDarkMode = 1u << 3;
constexpr uint16_t kBitListeningHub = 1u << 4;
constexpr uint16_t kBitShowNav = 1u << 5;
constexpr uint16_t kBitCoverEnabled = 1u << 6;
constexpr uint16_t kAccentShift = 8u;
constexpr uint16_t kAccentMask = 0x0Fu;
}

void load(Values *values, size_t accent_count, uint8_t preset_count)
{
    // Denver enters the music interface directly from the stock game menu.
    if (!values)
        return;
    values->setup_complete = true;
    denver_state_load_equalizer(values->equalizer_preset, values->equalizer_custom_bands, preset_count);
    uint16_t bits = 0;
    if (denver_state_load_gui(bits)) {
        values->gapless = (bits & kBitGapless) != 0;
        values->replay_gain = (bits & kBitReplayGain) != 0;
        values->quick_seek = (bits & kBitQuickSeek) != 0;
        values->dark_mode = (bits & kBitDarkMode) != 0;
        values->listening_hub = (bits & kBitListeningHub) != 0;
        // Denver relies on the bottom transport dock for Play/Pause and Next/Prev.
        lyra::gui::internal::s_show_nav = true;
        lyra::gui::internal::s_denver_cover_enabled = (bits & kBitCoverEnabled) != 0;
        const uint8_t accent = static_cast<uint8_t>((bits >> kAccentShift) & kAccentMask);
        if (accent_count && accent < accent_count)
            values->accent_colour = accent;
    }
}

esp_err_t save(const Values &values)
{
    uint16_t bits = 0;
    if (values.gapless) bits |= kBitGapless;
    if (values.replay_gain) bits |= kBitReplayGain;
    if (values.quick_seek) bits |= kBitQuickSeek;
    if (values.dark_mode) bits |= kBitDarkMode;
    if (values.listening_hub) bits |= kBitListeningHub;
    if (lyra::gui::internal::s_show_nav) bits |= kBitShowNav;
    if (lyra::gui::internal::s_denver_cover_enabled) bits |= kBitCoverEnabled;
    bits |= static_cast<uint16_t>((values.accent_colour & kAccentMask) << kAccentShift);
    denver_state_save_gui(bits);
    const auto status = lyra::audio::status();
    if (!status.playing || status.paused) {
        return denver_state_flush();
    }
    return ESP_OK;
}
}  // namespace lyra::gui_settings

/*
 * SPDX-FileCopyrightText: 2026 Emotivate Lyra contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "lyra_gui.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "gui/lyra_gui_internal.h"

using namespace lyra::gui::internal;

bool lyra_gui_platform_back()
{
    if (!s_screen || s_setup_pending) return false;
    if (s_scan_overlay || s_sort_overlay) return false;
    if (close_notice()) return false;
    if (close_confirm_overlay()) return false;
    if (file_viewer_close_overlay()) return false;
    if (s_volume_popup) {
        close_volume_popup();
        return false;
    }
    if (s_queue_add_popup) {
        lv_obj_delete(s_queue_add_popup);
        return false;
    }
    if (s_playlist_picker) {
        close_playlist_picker();
        return false;
    }
    if (close_player_overlays()) return false;
#if defined(LYRA_PLATFORM_DENVER)
    if (s_view == View::Menu ||
        (s_launched_in_ebook && s_view == View::Ebook && s_navigation_depth == 0)) {
        return true;
    }
#else
    if (s_view == View::Menu) return true;
#endif
    nav_back_cb(nullptr);
    return false;
}

void lyra_gui_platform_volume(int direction)
{
    if (!s_screen || !direction) return;
    const int current = display_volume_percent(lyra::audio::status().volume_percent);
    const auto display = static_cast<uint8_t>(std::clamp(current + (direction > 0 ? 5 : -5), 0, 100));
    const auto volume = audio_volume_percent_from_display(display);
    if (lyra::audio::set_volume(volume) != ESP_OK) return;
    update_status_volume_label(volume);
    if (s_volume_popup) {
        close_volume_popup();
        show_volume_popup_cb(nullptr);
    } else {
        lyra::audio::save_volume();
    }
}

bool lyra_gui_platform_swipe_blocked()
{
    return !s_screen || s_setup_pending || s_player_progress_dragging ||
           s_volume_popup || s_queue_add_popup || s_playlist_picker ||
           s_confirm_overlay || s_scan_overlay || s_sort_overlay ||
           has_notice_overlay() || has_player_overlay() || file_viewer_has_overlay();
}

bool lyra_gui_platform_swipe(int direction)
{
    if (lyra_gui_platform_swipe_blocked()) return false;

    if (s_view == View::Player) {
        if (direction == 0) {
            request_manual_queue_move(1);
            return true;
        } else if (direction == 1) {
            request_manual_queue_move(-1);
            return true;
        } else if (direction == 2 || direction == 3) {
#if defined(LYRA_PLATFORM_DENVER)
            lyra_gui_platform_volume(direction == 2 ? 1 : -1);
#else
            player_toggle_lyrics(direction);
#endif
            return true;
        }
    }

    if (s_view == View::FileViewer) {
        return file_viewer_handle_swipe(direction);
    }

#if !defined(LYRA_PLATFORM_DENVER)
    if (s_view == View::Calendar) {
        if (direction == 0) {
            calendar_shift_month(1);
            return true;
        } else if (direction == 1) {
            calendar_shift_month(-1);
            return true;
        }
    }
#endif

#if defined(LYRA_PLATFORM_DENVER)
    if ((direction == 2 || direction == 3) && s_scroll_body) {
        lv_obj_update_layout(s_scroll_body);
        const bool can_scroll = direction == 2 ?
            lv_obj_get_scroll_bottom(s_scroll_body) > 0 :
            lv_obj_get_scroll_top(s_scroll_body) > 0;
        if (can_scroll) {
            lv_obj_scroll_by_bounded(s_scroll_body, 0, direction == 2 ? -96 : 96, LV_ANIM_OFF);
            return true;
        }
    }
#endif

    if (s_list_page_count > 1) {
        if (direction == 0 || direction == 2) {
            if (s_list_page + 1 < s_list_page_count) {
                ++s_list_page;
                render(s_view);
                return true;
            }
        } else if (direction == 1 || direction == 3) {
            if (s_list_page > 0) {
                --s_list_page;
                render(s_view);
                return true;
            }
        }
    }

    return false;
}

#if defined(LYRA_PLATFORM_DENVER)
esp_err_t lyra_gui_platform_save_queue()
{
    const auto audio_status = lyra::audio::status();
    const esp_err_t stopped = lyra::audio::stop_and_wait(0);
    return stopped == ESP_OK ? save_active_queue_snapshot(audio_status) : stopped;
}
#endif

esp_err_t lyra_gui_show_boot(lv_display_t *display)
{
    if (!display) return ESP_ERR_INVALID_ARG;
    lv_obj_t *screen = lv_display_get_screen_active(display);
    if (!screen) return ESP_FAIL;

    lv_obj_clean(screen);
    release_boot_image();
    lv_obj_set_style_bg_color(screen, lv_color_hex(kBootBackgroundRgb), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(screen, 0, 0);
    lv_obj_set_style_pad_all(screen, 0, 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    const size_t boot_image_bytes = static_cast<size_t>(kBootImageWidth) *
        kBootImageHeight * sizeof(uint16_t);
    auto *pixels = static_cast<uint16_t *>(heap_caps_malloc(
        boot_image_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!pixels) return ESP_ERR_NO_MEM;
    if (!lyra::media::decode_png(boot_png_start,
                                 static_cast<size_t>(boot_png_end - boot_png_start),
                                 pixels, kBootImageWidth, kBootImageHeight,
                                 false, kBootBackgroundRgb)) {
        heap_caps_free(pixels);
        return ESP_FAIL;
    }

    s_boot_image_pixels = reinterpret_cast<uint8_t *>(pixels);
    s_boot_image_descriptor.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_boot_image_descriptor.header.cf = LV_COLOR_FORMAT_RGB565;
    s_boot_image_descriptor.header.w = kBootImageWidth;
    s_boot_image_descriptor.header.h = kBootImageHeight;
    s_boot_image_descriptor.header.stride = kBootImageWidth * sizeof(uint16_t);
    s_boot_image_descriptor.data_size = boot_image_bytes;
    s_boot_image_descriptor.data = s_boot_image_pixels;

    lv_obj_t *image = lv_image_create(screen);
    lv_image_set_src(image, &s_boot_image_descriptor);
    lv_obj_set_pos(image, (kScreenWidth - kBootImageWidth) / 2,
                   (kScreenHeight - kBootImageHeight) / 2);

    ESP_LOGI(kTag, "Embedded boot graphic prepared");
    return ESP_OK;
}

esp_err_t lyra_gui_start(lv_display_t *display)
{
    if (display == nullptr) return ESP_ERR_INVALID_ARG;
    s_screen = lv_display_get_screen_active(display);
    if (s_screen == nullptr) return ESP_FAIL;
    release_boot_image();
    lyra::font::init();

    s_current_track = 0;
    s_selected_playlist = 0;
    s_library_tab = LibraryTab::Songs;
    s_artist_detail_tab = ArtistDetailTab::Songs;
    s_sort_section = lyra::media::SortSection::Songs;
    while (s_navigation_depth) pop_navigation_state();
    s_scroll_body = nullptr;
    s_pending_scroll_restore_y = -1;
    s_playback_scope = PlaybackScope::Single;
    clear_saved_queue();
    s_saved_queue_pending = lyra::media::queue_snapshot_exists();
    s_saved_playback_position_ms = 0;
    s_saved_playback_position_pending = false;
    s_has_active_queue = false;
    s_queue_position = 0;
    s_queue_position_valid = false;
    copy_ui_text(s_playback_folder_path, sizeof(s_playback_folder_path), "/sdcard");
    reset_shuffle_queue();
    s_audio_eof_seen = false;
    s_gapless = true;
    s_replay_gain = true;
    s_crossfade_seconds = 0;
    s_brightness_percent = 72;
    s_date_format = DateFormat::DayMonthYear;
    s_use_24_hour = true;
    s_dst_enabled = false;
#if defined(LYRA_PLATFORM_DENVER)
    s_quick_seek = false;
    s_dark_mode = false;
    s_listening_hub = true;
    s_show_nav = true;
    s_denver_cover_enabled = true;
    s_theme = Theme::Standard;
    s_accent_colour = 1;
#else
    s_dark_mode = true;
    s_listening_hub = true;
    s_theme = Theme::Standard;
    s_neon_hud = false;
    s_accent_colour = 0;
#endif
    s_speaker_output_enabled = lyra::audio::kDefaultSpeakerOutputEnabled;
    s_equalizer_preset = EqualizerPreset::Custom;
    std::memset(s_equalizer_custom_bands, 0, sizeof(s_equalizer_custom_bands));
    s_debug_tab = DebugTab::Info;
    s_debug_status[0] = '\0';
    s_sleep_timer_minutes = 0;
    s_sleep_timer_deadline_us = 0;
    s_clock_input_kind = ClockInputKind::Time;
    std::strcpy(s_clock_input_digits, "0000");
    s_clock_input_cursor = 0;
    s_clock_input_pm = false;
    s_pending_track_advance = false;
    s_pending_track_advance_us = 0;
    s_crossfade_fade_in_started_us = 0;
    s_crossfade_fade_in_ends_us = 0;
    s_crossfade_fade_out_started_us = 0;
    s_crossfade_fade_out_ends_us = 0;
    s_crossfade_transition_direction = 0;
    s_crossfade_pause_pending = false;
    load_user_settings();
    copy_ui_text(s_track_list_title, sizeof(s_track_list_title),
                 lyra::i18n::tr(lyra::i18n::StringId::AllSongs));
    apply_theme_palette();
    const esp_err_t speaker_output_result =
        lyra::audio::set_speaker_output_enabled(s_speaker_output_enabled);
    if (speaker_output_result != ESP_OK) {
        ESP_LOGW(kTag, "could not restore on-board speaker output: %s",
                 esp_err_to_name(speaker_output_result));
    }
    apply_equalizer_to_audio();
    const esp_err_t brightness_result = lyra_board_display_set_brightness(s_brightness_percent);
    if (brightness_result != ESP_OK) {
        ESP_LOGW(kTag, "could not restore display brightness: %s",
                 esp_err_to_name(brightness_result));
    }
    s_search_query[0] = '\0';
    s_submitted_search_query[0] = '\0';
    s_library_keyboard_symbols = false;
    s_search_category = lyra::media::SearchCategory::Songs;
    s_submitted_search_category = lyra::media::SearchCategory::Songs;
    s_playlist_name[0] = '\0';
    s_playlist_manage_mode = false;
    const lyra::media::Status status = lyra::media::status();
    s_seen_catalog_generation = status.catalog_generation;
    s_seen_scanning = status.scanning;
    s_seen_artwork_generation = status.artwork_generation;
    s_seen_duration_generation = status.duration_generation;
    s_seen_sorting_generation = status.sorting_generation;
    s_seen_search_generation = lyra::media::search_status().generation;
#if defined(LYRA_PLATFORM_DENVER)
    volatile uint32_t *launch_mode = reinterpret_cast<volatile uint32_t *>(0x0207E19Cu);
    s_launched_in_ebook = (*launch_mode == 3u);
    const View start_view = s_launched_in_ebook ? View::Ebook : View::Menu;
    *launch_mode = 0u;
    render(s_setup_pending ? View::SetupWelcome : start_view);
#else
    render(s_setup_pending ? View::SetupWelcome : View::Menu);
#endif
#if defined(LYRA_PLATFORM_DENVER)
    // 500 ms avoids 10 FPS full-frame SDRAM memcpy churn during AAC/FLAC playback
    // and cuts active-screen battery draw while keeping track advance responsive.
    lv_timer_create(player_progress_poll_cb, 500, nullptr);
#else
    lv_timer_create(player_progress_poll_cb, 250, nullptr);
#endif
    // The crossfade envelope must not force full player-screen redraws. Keep
    // its gain work isolated from normal progress/UI refreshes.
    lv_timer_create(crossfade_poll_cb, 100, nullptr);
    lv_timer_create(catalog_poll_cb, 500, nullptr);
    ESP_LOGI(kTag, "Lyra GUI created with MicroSD-backed catalog and native multi-format playback");
    return ESP_OK;
}

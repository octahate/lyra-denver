#include "denver_board.h"
#include "denver_audio.h"
#include "denver_sd.h"
#include "denver_wav.h"
#include "denver_aac.h"
#include "denver_alac.h"
#include "denver_lvgl.h"
#include "denver_flash_font.h"
#include "denver_runtime.h"
#include "denver_spectrum.h"
#include "denver_state.h"
#include "lyra_audio.h"
#include "lyra_denver_audio.h"
#include "lyra_denver_catalog.h"
#include "lyra_gui.h"
#include "lyra_media.h"
#include <cstdint>
#include <cstring>

namespace lyra::gui::internal {
extern bool s_has_active_queue;
extern bool s_saved_queue_pending;
extern size_t s_current_track;
bool restore_saved_queue_if_pending();
bool resume_saved_track_if_pending();
void refresh_menu_after_queue_restore();
void flush_denver_bookmarks();
void request_manual_queue_move(int direction);
bool is_player_visualizer_active();
esp_err_t save_active_queue_snapshot(const lyra::audio::Status &audio_status);
}

extern "C" {
extern void (*__init_array_start[])();
extern void (*__init_array_end[])();
extern void (*__fini_array_start[])();
extern void (*__fini_array_end[])();
void lyra_denver_begin_loop(unsigned manual_input);
uint32_t lyra_denver_step();
uint32_t lyra_denver_result();
uint32_t lyra_denver_save_state();
volatile struct DenverStepDiag denver_step_diag;
}

namespace {
enum : uint32_t {
    gui_started = 1,
    indexed_music = 2,
    audio_played = 4,
    exited_with_back = 8,
    runtime_abort = 16,
};

uint32_t outcome;
uint32_t last_check;
bool poll_stock_keys;

bool installed_launch;
bool card_seen;
bool card_removed;
bool power_off_requested;
uint32_t last_sd_probe;
uint32_t last_usb_poll;
int stock_sd_divider = -1;
unsigned sd_clock_factor = 1;
uint32_t library_save_result;
const char *clock_sync = "none";
struct {
    uint32_t refresh, draw_audio, layout_audio, strips, buffer;
} slowest_refresh;

constexpr unsigned kLogRingSize = 10;
constexpr unsigned kLogLineLen = 40;
char log_ring[kLogRingSize][kLogLineLen];
unsigned log_ring_head;
unsigned log_ring_count;
bool log_file_ready;
uint32_t last_log_flush_ms;

void append_log_ring(const char *tag, const char *detail)
{
    char *dst = log_ring[log_ring_head];
    log_ring_head = (log_ring_head + 1u) % kLogRingSize;
    if (log_ring_count < kLogRingSize) ++log_ring_count;
    const uint32_t ms = denver_ticks_ms();
    if (detail && *detail) {
        lv_snprintf(dst, kLogLineLen, "%u %s %s", (unsigned)ms, tag ? tag : "?", detail);
    } else {
        lv_snprintf(dst, kLogLineLen, "%u %s", (unsigned)ms, tag ? tag : "?");
    }
}

void write_auto_log(bool safe_lvgl)
{
    if (!denver_state_enabled() || card_removed || (installed_launch && !denver_sd_controller_ready()))
        return;
    constexpr char path[] = "LYRALOG.TXT";
    int file = denver_sd_open_state(path, log_file_ready ? 0 : 1);
    if (file < 0 || file > 3) {
        file = denver_sd_open_state(path, log_file_ready ? 1 : 0);
        if (file < 0 || file > 3) return;
    }
    log_file_ready = true;
    const auto audio_diag = denver_mp3_read_diagnostics();
    const auto audio_st = lyra::audio::status();
    lv_mem_monitor_t mem{};
    if (safe_lvgl) lv_mem_monitor(&mem);
    const char *assert_file = nullptr;
    unsigned assert_line = 0;
    denver_lvgl_assert_info(&assert_file, &assert_line);

    char log_text_buf[1024];
    const int sd_div_now = stock_sd_divider >= 0
        ? (int)(sd_clock_factor * ((unsigned)stock_sd_divider + 1u) - 1u) : -1;
    int pos = lv_snprintf(log_text_buf, sizeof(log_text_buf),
        "=== LYRA DENVER LOG (LY39) ===\n"
        "Up:%us Step:%u Out:0x%x Trk:%u Lib:%s SD:%d>%d\n"
        "Heap:%uB LV:%u/%u max:%u frag:%u%%\n"
        "Aud:%s%s %u/%ums mp3_f:%u slots:%u heap:%u empty:%u\n"
        "PCM:f=%u [%u,%u,%u,%u] miss:[%u,%u,%u,%u] blk:%u\n"
        "AAC:st=%u %ux%u max:%ums FLAC:%u max:%ums\n"
        "Assert:%s:%u\n"
        "Events:\n",
        (unsigned)(denver_ticks_ms() / 1000u), (unsigned)denver_step_diag.step_count,
        (unsigned)outcome, (unsigned)lyra::media::track_count(),
        lyra_denver_library_restored() ? "SD" : "scan",
        stock_sd_divider, sd_div_now,
        (unsigned)denver_heap_largest_free(),
        (unsigned)mem.free_size, (unsigned)(mem.total_size - mem.free_size),
        (unsigned)mem.max_used, (unsigned)mem.frag_pct,
        audio_st.playing ? (audio_st.paused ? "PAUSE" : "PLAY") : "IDLE",
        audio_st.eof ? "(EOF)" : "",
        (unsigned)audio_st.position_ms, (unsigned)audio_st.duration_ms,
        (unsigned)audio_diag.last_start_failure, (unsigned)denver_audio_trace.mp3_slots,
        (unsigned)denver_mp3_start_trace.heap_bytes, (unsigned)audio_diag.empty_refills,
        (unsigned)denver_audio_trace.pcm_start_failure,
        (unsigned)denver_pcm_failures[0], (unsigned)denver_pcm_failures[1],
        (unsigned)denver_pcm_failures[2], (unsigned)denver_pcm_failures[3],
        (unsigned)denver_pcm_missed_reloads(0), (unsigned)denver_pcm_missed_reloads(1),
        (unsigned)denver_pcm_missed_reloads(2), (unsigned)denver_pcm_missed_reloads(3),
        (unsigned)denver_audio_trace.pcm_buffer_bytes,
        (unsigned)denver_aac_load_stage,
        (unsigned)denver_aac_slots, (unsigned)denver_aac_block_bytes,
        (unsigned)denver_aac_max_fill_ms,
        (unsigned)denver_flac_slots, (unsigned)denver_flac_max_fill_ms,
        assert_file ? assert_file : "none", assert_line);
    if (pos < 0) pos = 0;
    const unsigned start = log_ring_count == kLogRingSize ? log_ring_head : 0u;
    for (unsigned i = 0; i < log_ring_count && pos < (int)sizeof(log_text_buf) - 4; ++i) {
        const char *line = log_ring[(start + i) % kLogRingSize];
        const int n = lv_snprintf(log_text_buf + pos, sizeof(log_text_buf) - (size_t)pos, " %s\n", line);
        if (n > 0) pos += n;
        if (pos >= (int)sizeof(log_text_buf) - 1) {
            pos = (int)sizeof(log_text_buf) - 1;
            break;
        }
    }
    while (pos < (int)sizeof(log_text_buf) - 1) log_text_buf[pos++] = ' ';
    log_text_buf[sizeof(log_text_buf) - 1] = '\n';
    denver_sd_write(file, log_text_buf, sizeof(log_text_buf));
    denver_sd_close(file);
    last_log_flush_ms = denver_ticks_ms();
}

bool sd_removed(uint32_t now)
{
    if (!installed_launch) return false;
    const bool ready = denver_sd_controller_ready();
    if (!card_seen && !ready) return false;
    if (!ready) return true;
    card_seen = true;
    if (now - last_sd_probe < 2000) return false;
    last_sd_probe = now;
    const auto audio = lyra::audio::status();
    // Streaming already exercises the driver. Avoid adding SD traffic
    // during playback or while the scanner is reading the card.
    if ((audio.playing && !audio.paused) || lyra::media::status().scanning)
        return false;
    return !denver_sd_probe_card();
}

void sync_mac_clock()
{
    constexpr char path[] = "LYRATIME.DAT";
    const int file = denver_sd_open_metadata(path);
    if (file < 0 || file > 3) return;
    uint8_t request[12];
    const bool read = denver_sd_size(file) == sizeof(request) &&
                      denver_sd_read(file, request, sizeof(request)) == sizeof(request);
    denver_sd_close(file);
    if (!read || memcmp(request, "LYRT", 4)) return;
    const int ack = denver_sd_open_state(path, 0);
    if (ack < 0 || ack > 3) { clock_sync = "file locked"; return; }
    // Consume once: relaunching Lyra must not turn the clock back.
    const bool consumed = denver_sd_write(ack, "DONE", 4) == 4;
    const int closed = denver_sd_close(ack);
    if (!consumed || closed) { clock_sync = "write failed"; return; }
    clock_sync = denver_rtc_set(request[4] | (request[5] << 8), request[6], request[7],
                               request[8], request[9], request[10]) ? "set" : "rejected";
}

void run_application()
{
    for (auto *constructor = __init_array_start; constructor != __init_array_end; ++constructor)
        (*constructor)();

    if (installed_launch) {
        denver_state_enable();
        sync_mac_clock();
        const int debug = denver_sd_open_metadata("LYRADEBUG.TXT");
        if (debug >= 0 && debug <= 3) {
            char flags[2]{};
            denver_sd_read(debug, flags, 1);
            denver_sd_close(debug);
            if (flags[0] >= '0' && flags[0] <= '3')
                denver_set_debug_flags(flags[0] - '0');
        }
        // Installed playback uses quarter speed to reduce audible SD noise.
        sd_clock_factor = 4;
        stock_sd_divider = denver_sd_slow_clock_begin(sd_clock_factor);
    }

    const bool media_ready = lyra::media::init() == ESP_OK;
    if (media_ready && lyra::audio::init() == ESP_OK) {
        denver_flash_font_prewarm();
        lv_init();
        lv_display_t *display = denver_lvgl_attach();
        if (display && lyra_gui_start(display) == ESP_OK) {
            lyra_denver_begin_loop(0);
            denver_log_event("BOOT", lyra_denver_library_restored() ? "restored" : "scan", true);
            while (!lyra_denver_step()) {
                // A long redraw has already crossed a tick. Check touch
                // again immediately instead of waiting for one more.
                if (!denver_step_diag.last_total_ms) {
                    const auto audio = lyra::audio::status();
                    const bool playing = audio.playing && !audio.paused;
                    if (denver_screen_is_blanked()) {
                        // Cut wakeups by 5x while playing blanked (audio DMA/MP3
                        // ring holds 70-416 ms) and 20x when blanked & idle.
                        denver_idle_ms(playing ? 5u : 20u);
                    } else if (!denver_touch_is_pressed() && !lyra::media::status().scanning) {
                        // 250 Hz polling keeps touch instant (<=4 ms) and audio DMA
                        // well fed while saving ~10M insns/sec during AAC/FLAC playback.
                        denver_idle_ms(4u);
                    } else {
                        denver_idle_tick();
                    }
                }
            }
        }
        if (denver_state_enabled() && !card_removed && denver_sd_controller_ready()) {
            lyra_denver_save_state();
            denver_log_event("EXIT", power_off_requested ? "poweroff" : "clean", true);
        }
        lyra::audio::stop_and_wait(0);
        denver_flash_font_shutdown();
        denver_lvgl_detach();
        lv_deinit();
    }
    if (media_ready)
        lyra::media::shutdown();
    if (power_off_requested) {
        denver_screen_set_blanked(false);
        denver_request_power_off();
    }

    for (auto *destructor = __fini_array_end; destructor != __fini_array_start;)
        (*--destructor)();
}
}

extern "C" void lyra_denver_begin_loop(unsigned usb_driven)
{
    outcome |= gui_started;
    denver_lvgl_enable_manual_input();
    poll_stock_keys = !usb_driven;
    denver_volume_button(poll_stock_keys);
    last_check = denver_ticks();
    last_sd_probe = last_check;
    last_usb_poll = last_check;
    card_seen = installed_launch && denver_sd_controller_ready();
}

extern "C" uint32_t lyra_denver_step()
{
    const uint32_t started = denver_ticks();
    uint32_t previous = started;
    auto checkpoint = [&](unsigned part) {
        const uint32_t now = denver_ticks();
        const uint32_t elapsed = now - previous;
        denver_step_diag.last_parts[part] = elapsed;
        if (elapsed > denver_step_diag.max_parts[part])
            denver_step_diag.max_parts[part] = elapsed;
        previous = now;
    };
    denver_step_diag.sub_indev_read_ms = 0;
    denver_step_diag.sub_frame_begin_ms = 0;
    denver_step_diag.sub_frame_strip_ms = 0;
    denver_step_diag.sub_frame_present_ms = 0;
    denver_step_diag.sub_frame_audio_ms = 0;
    denver_step_diag.sub_render_ms = 0;
    denver_step_diag.sub_style_root_ms = 0;
    denver_step_diag.sub_status_bar_ms = 0;
    denver_step_diag.refresh_ms = 0;
    denver_step_diag.refresh_buffer_bytes = 0;
    denver_step_diag.refresh_strips = 0;
    denver_step_diag.layout_audio_ms = 0;
    // Return SD ownership to the stock USB handler after it detects a host.
    if (installed_launch && started - last_usb_poll >= 250) {
        last_usb_poll = started;
        if (denver_poll_usb_host())
            return 1;
    }
    if (sd_removed(started)) {
        card_removed = true;
        return 1;
    }
    if (denver_lvgl_exit_requested()) {
        outcome |= exited_with_back;
        return 1;
    }
    checkpoint(0);
    lyra_denver_audio_poll();
    checkpoint(1);
    denver_lvgl_service();
    lyra_denver_audio_poll();
    checkpoint(2);
    lyra_denver_catalog_poll();
    // Restore queue metadata on boot once scanning finishes (keep full stock heap
    // free on the Home Menu; play/Now Playing lazily resumes the saved track).
    if (installed_launch && !lyra::gui::internal::s_has_active_queue &&
        lyra::gui::internal::s_saved_queue_pending && !lyra::media::status().scanning) {
        if (lyra::gui::internal::restore_saved_queue_if_pending()) {
            lyra::gui::internal::refresh_menu_after_queue_restore();
        }
    }
    // Write the completed index during idle time, or on exit if playback
    // spans the rest of the session.
    if (installed_launch && denver_sd_controller_ready() &&
        lyra_denver_library_needs_save() && !lyra::audio::status().playing)
        library_save_result = lyra_denver_save_library();
    checkpoint(3);
    const int volume = denver_volume_button(poll_stock_keys);
    if (volume == 1 || volume == -1) {
        lyra_gui_platform_volume(volume);
    } else if (volume == 2) {
        lyra::gui::internal::request_manual_queue_move(1);
    } else if (volume == -2) {
        lyra::gui::internal::request_manual_queue_move(-1);
    }

    const uint32_t now = denver_ticks();
    // Auto-Sleep / Screen Timeout: auto-blank backlight on ALL screens when idle
    // (20s while playing music, 30s when paused/on menus; skipped during library scan).
    // Never write queue snapshots to SD mid-playback (would starve/stop audio on 1/4 SD clock).
    if (!denver_screen_is_blanked() && !lyra::media::status().scanning) {
        const auto audio = lyra::audio::status();
        const uint32_t timeout_ms = (audio.playing && !audio.paused) ? 20000u : 30000u;
        if (now - denver_touch_last_interaction_ms() >= timeout_ms) {
            denver_screen_set_blanked(true);
            denver_lvgl_set_blanked(true);
            denver_spectrum_set_active(false);
        }
    }

    static uint32_t last_saved_queue_serial = 0;
    static uint32_t last_saved_queue_pos_ms = UINT32_MAX;

    const int power_event = denver_power_button(false);
    if (power_event == 2) {
        power_off_requested = true;
        return 1;
    }
    if (power_event == 1) {
        const bool next_blank = !denver_screen_is_blanked();
        denver_screen_set_blanked(next_blank);
        denver_lvgl_set_blanked(next_blank);
        denver_touch_reset_inactivity();
        if (next_blank) {
            denver_spectrum_set_active(false);
            const auto audio = lyra::audio::status();
            if (installed_launch && denver_sd_controller_ready() &&
                lyra::gui::internal::s_has_active_queue && (!audio.playing || audio.paused) &&
                (audio.playback_serial != last_saved_queue_serial ||
                 audio.position_ms != last_saved_queue_pos_ms)) {
                if (lyra::gui::internal::save_active_queue_snapshot(audio) == ESP_OK) {
                    last_saved_queue_serial = audio.playback_serial;
                    last_saved_queue_pos_ms = audio.position_ms;
                }
            }
        }
    }

    // Persist playback queue snapshot when paused (never synchronously mid-playback on 1/4 SD clock).
    if (installed_launch && denver_sd_controller_ready() && lyra::gui::internal::s_has_active_queue) {
        static bool last_was_paused = true;
        const auto audio = lyra::audio::status();
        const bool just_paused = audio.playing && audio.paused && !last_was_paused;
        if (just_paused &&
            (audio.playback_serial != last_saved_queue_serial ||
             audio.position_ms != last_saved_queue_pos_ms)) {
            if (lyra::gui::internal::save_active_queue_snapshot(audio) == ESP_OK) {
                last_saved_queue_serial = audio.playback_serial;
                last_saved_queue_pos_ms = audio.position_ms;
            }
        }
        last_was_paused = audio.paused;
    }
    checkpoint(4);
    lyra_denver_audio_poll();
    // While the screen is blanked, throttle LVGL timers to 250ms (keeps track EOF
    // auto-advance and sleep timer active while eliminating marquee/DMA/SDRAM churn).
    static uint32_t last_blanked_lvgl_ms = 0;
    const bool screen_blanked = denver_screen_is_blanked();
    if (!screen_blanked || (now - last_blanked_lvgl_ms >= 250u)) {
        last_blanked_lvgl_ms = now;
        lv_timer_handler();
    }
    checkpoint(5);
    if (!screen_blanked) {
        denver_lvgl_dispatch_swipe();
    }
    checkpoint(6);
    lyra_denver_audio_poll();
    checkpoint(7);
    const uint32_t elapsed = previous - started;
    denver_step_diag.last_total_ms = elapsed;
    if (elapsed > denver_step_diag.max_total_ms)
        denver_step_diag.max_total_ms = elapsed;
    if (denver_step_diag.refresh_ms > slowest_refresh.refresh) {
        slowest_refresh.refresh = denver_step_diag.refresh_ms;
        slowest_refresh.draw_audio = denver_step_diag.sub_frame_audio_ms;
        slowest_refresh.layout_audio = denver_step_diag.layout_audio_ms;
        slowest_refresh.strips = denver_step_diag.refresh_strips;
        slowest_refresh.buffer = denver_step_diag.refresh_buffer_bytes;
    }
    ++denver_step_diag.step_count;
    const uint32_t current_now = denver_ticks();
    if (current_now - last_check >= 250) {
        last_check = current_now;
        if (lyra::media::track_count()) outcome |= indexed_music;
        if (!(outcome & audio_played)) {
            const auto audio = lyra::audio::status();
            if (audio.playing && !audio.paused && audio.position_ms >= 2000)
                outcome |= audio_played;
        }
    }
    return 0;
}

extern "C" void denver_log_event(const char *tag, const char *detail, bool flush_now)
{
    append_log_ring(tag, detail);
    if (!installed_launch) return;
    // Never write LYRALOG.TXT to SD while audio is actively streaming on the 1/4-speed SD clock.
    const auto audio = lyra::audio::status();
    if (audio.playing && !audio.paused) return;
    if (flush_now || (denver_ticks_ms() - last_log_flush_ms >= 3000u)) {
        write_auto_log(true);
    }
}

extern "C" uint32_t denver_get_diagnostic_text(char *out, uint32_t capacity)
{
    if (!out || capacity < 64) return 0;
    const auto audio_diag = denver_mp3_read_diagnostics();
    const auto audio_st = lyra::audio::status();
    lv_mem_monitor_t mem{};
    lv_mem_monitor(&mem);

    const uint32_t uptime_s = denver_ticks_ms() / 1000u;
    const uint32_t heap_free = denver_heap_largest_free();

    int written = lv_snprintf(out, capacity,
        "=== LYRA DENVER PERFORMANCE LOG ===\n"
        "Build: LY39 | Uptime: %us | Steps: %u\n"
        "Library: %s, save=%u | clock: %s\n"
        "Loop Time: last=%ums, max=%ums\n"
        "\n"
        "[Step Breakdown (last / max)]\n"
        "  0 Exit Check:    %u / %u ms\n"
        "  1 Audio Poll 1:  %u / %u ms\n"
        "  2 LVGL Input:    %u / %u ms\n"
        "  3 Catalog Poll:  %u / %u ms\n"
        "  4 Hardware Keys: %u / %u ms\n"
        "  5 UI Renderer:   %u / %u ms\n"
        "  6 Swipe Dispatch:%u / %u ms\n"
        "  7 Audio Poll 2:  %u / %u ms\n"
        "\n"
        "[Display & Graphics]\n"
        "  Frames submitted: %u\n"
        "  Frames failed:    %u\n"
        "  Last bad rect:    [%d, %d, %d, %d]\n"
        "  LVGL refresh:     %u ms\n"
        "  Dirty strips:     %u\n"
        "  Strip buffer:     %u B\n"
        "  Strip flush (YUV):%u ms\n"
        "  Full redraws: %u | Max acquire/present: %u/%u ms\n"
        "  Audio in draw:    %u ms\n"
        "  Worst refresh: %u ms, audio draw/layout %u/%u ms, %u strips, %u B\n"
        "\n"
        "[Audio Subsystem]\n"
        "  State:            %s%s\n"
        "  Position:         %u / %u ms\n"
        "  Empty refills:    %u\n"
        "  Longest gap:      %u ms\n"
        "  Start failures:   %u\n"
        "  MP3 start heap=%u B, attempts=%u, init=%u, status=%u, DAC=%08x\n"
        "  Flags=%u MP3 slots=%u PCM block=%u\n"
        "  Refills=%u max=%ums PCM underruns=%u error=%u\n"
        "  Last PCM errors (WAV/AIFF, FLAC, ALAC): %u/%u/%u\n"
        "  Missed PCM reloads (WAV/AIFF, FLAC, ALAC): %u/%u/%u\n"
        "  FLAC slots=%u max=%ums | ALAC stage=%u slots=%ux%u max=%ums\n"
        "  RAM silence: %u | 16K reads: %u\n"
        "  SD divider wrote %d>%d x%u\n"
        "\n"
        "[Memory & Heaps]\n"
        "  OS Heap largest:  %u bytes\n"
        "  LVGL Heap free:   %u bytes\n"
        "  LVGL Heap used:   %u bytes (max %u)\n"
        "  LVGL Frag:        %u%%\n"
        "\n"
        "[User Interaction]\n"
        "  Pointer touches:  %u\n"
        "===================================\n",
        uptime_s, denver_step_diag.step_count,
        lyra_denver_library_restored() ? "SD index" : "scan", library_save_result, clock_sync,
        denver_step_diag.last_total_ms, denver_step_diag.max_total_ms,
        denver_step_diag.last_parts[0], denver_step_diag.max_parts[0],
        denver_step_diag.last_parts[1], denver_step_diag.max_parts[1],
        denver_step_diag.last_parts[2], denver_step_diag.max_parts[2],
        denver_step_diag.last_parts[3], denver_step_diag.max_parts[3],
        denver_step_diag.last_parts[4], denver_step_diag.max_parts[4],
        denver_step_diag.last_parts[5], denver_step_diag.max_parts[5],
        denver_step_diag.last_parts[6], denver_step_diag.max_parts[6],
        denver_step_diag.last_parts[7], denver_step_diag.max_parts[7],
        denver_display_trace.submitted_frames,
        denver_display_trace.failed_frames,
        denver_display_trace.last_bad_area[0], denver_display_trace.last_bad_area[1],
        denver_display_trace.last_bad_area[2], denver_display_trace.last_bad_area[3],
        denver_step_diag.refresh_ms,
        denver_step_diag.refresh_strips,
        denver_step_diag.refresh_buffer_bytes,
        denver_step_diag.sub_frame_strip_ms,
        denver_full_redraws, denver_frame_acquire_max_ms, denver_frame_present_max_ms,
        denver_step_diag.sub_frame_audio_ms,
        slowest_refresh.refresh, slowest_refresh.draw_audio, slowest_refresh.layout_audio,
        slowest_refresh.strips, slowest_refresh.buffer,
        audio_st.playing ? (audio_st.paused ? "PAUSED" : "PLAYING") : "IDLE",
        audio_st.eof ? " (EOF)" : "",
        audio_st.position_ms, audio_st.duration_ms,
        audio_diag.empty_refills,
        audio_diag.longest_service_gap_ms,
        audio_diag.last_start_failure,
        denver_mp3_start_trace.heap_bytes, denver_mp3_start_trace.attempts,
        denver_mp3_start_trace.init_result, denver_mp3_start_trace.stock_status,
        denver_mp3_start_trace.stock_callback,
        denver_debug_flags, denver_audio_trace.mp3_slots, denver_audio_trace.pcm_buffer_bytes,
        denver_audio_trace.refill_count, denver_audio_trace.refill_max_ms,
        denver_audio_trace.pcm_underruns, denver_audio_trace.pcm_start_failure,
        denver_pcm_failures[0], denver_pcm_failures[1], denver_pcm_failures[2],
        denver_pcm_missed_reloads(0), denver_pcm_missed_reloads(1), denver_pcm_missed_reloads(2),
        denver_flac_slots, denver_flac_max_fill_ms, denver_alac_load_stage,
        denver_alac_slots, denver_alac_block_bytes, denver_alac_max_fill_ms,
        denver_pcm_ram_silence_runs, denver_pcm_batch_reads,
        stock_sd_divider, stock_sd_divider < 0 ? -1 :
            static_cast<int>(sd_clock_factor * (stock_sd_divider + 1) - 1),
        sd_clock_factor,
        heap_free,
        (unsigned)mem.free_size, (unsigned)(mem.total_size - mem.free_size),
        (unsigned)mem.max_used, (unsigned)mem.frag_pct,
        denver_display_trace.pointer_presses
    );

    if (written < 0) written = 0;
    if ((uint32_t)written >= capacity) written = capacity - 1;
    out[written] = '\0';
    return static_cast<uint32_t>(written);
}

extern "C" bool denver_write_diagnostic_log()
{
    if (!denver_state_enabled() || (installed_launch && !denver_sd_controller_ready())) return false;
    constexpr char path[] = "LYRALOG.TXT";
    constexpr char signature[] = "=== LYRA DENVER ";
    const int old = denver_sd_open_metadata(path);
    int old_size = 0;
    if (old >= 0 && old <= 3) {
        char prefix[sizeof(signature) - 1];
        old_size = denver_sd_size(old);
        const int count = denver_sd_read(old, prefix, sizeof(prefix));
        denver_sd_close(old);
        if (old_size < 0 || old_size > 1536 || count != sizeof(prefix) ||
            memcmp(prefix, signature, sizeof(prefix)) != 0)
            return false;
    }
    const int file = denver_sd_open_state(path, old < 0 || old > 3);
    if (file < 0 || file > 3) return false;
    char buf[1536];
    uint32_t len = denver_get_diagnostic_text(buf, sizeof(buf));
    while (len < static_cast<uint32_t>(old_size)) buf[len++] = ' ';
    const int written = denver_sd_write(file, buf, len);
    return denver_sd_close(file) == 0 && written == static_cast<int>(len);
}

extern "C" uint32_t lyra_denver_result()
{
    const auto audio = denver_mp3_read_diagnostics();
    const uint32_t gap = audio.longest_service_gap_ms > 2047 ? 2047 : audio.longest_service_gap_ms;
    return outcome | (static_cast<uint32_t>(audio.last_start_failure) << 8) |
           (static_cast<uint32_t>(audio.empty_refills) << 12) | (gap << 20);
}

extern "C" uint32_t lyra_denver_save_state()
{
    if (!denver_state_enabled()) return ESP_ERR_INVALID_STATE;
    // Stop active audio DMA first (capturing queue position) before any SD writes.
    const esp_err_t queue = lyra_gui_platform_save_queue();
    library_save_result = lyra_denver_save_library();
    const esp_err_t catalog = lyra::media::save_catalog_state();
    lyra::gui::internal::flush_denver_bookmarks();
    lyra::audio::save_volume();
    const esp_err_t settings = denver_state_flush();
    if (queue != ESP_OK)
        return static_cast<uint32_t>(queue);
    if (catalog != ESP_OK)
        return static_cast<uint32_t>(catalog);
    if (library_save_result != ESP_OK)
        return library_save_result;
    return static_cast<uint32_t>(settings);
}

extern "C" uint32_t lyra_denver_entry(unsigned installed)
{
    installed_launch = installed == 1;
    log_ring_head = log_ring_count = 0;
    log_file_ready = false;
    last_log_flush_ms = 0;
    if (denver_runtime_run(run_application) != 0) {
        outcome |= runtime_abort;
        denver_wav_stop();
        denver_mp3_stop();
        append_log_ring("ABORT", "runtime_abort");
        write_auto_log(false);
        lyra::media::shutdown();
        denver_flash_font_reset();
        denver_lvgl_abandon();
    }
    if (installed_launch) denver_sd_slow_clock_end();
    denver_flash_font_reset();
    denver_runtime_cleanup();
    if (installed_launch && denver_screen_is_blanked())
        denver_screen_set_blanked(false);
    return lyra_denver_result();
}

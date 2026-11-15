#include "denver_board.h"
#include "denver_audio.h"
#include "denver_sd.h"
#include "denver_wav.h"
#include "denver_alac.h"
#include "denver_lvgl.h"
#include "denver_runtime.h"
#include "denver_spectrum.h"
#include "denver_state.h"
#include "lyra_audio.h"
#include "lyra_denver_audio.h"
#include "lyra_denver_catalog.h"
#include "lyra_gui.h"
#include "lyra_media.h"
#include <cstring>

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
uint32_t last_sd_probe;
uint32_t last_usb_poll;
int stock_sd_divider = -1;
unsigned sd_clock_factor = 1;
uint32_t library_save_result;
const char *clock_sync = "none";
struct {
    uint32_t refresh, draw_audio, layout_audio, strips, buffer;
} slowest_refresh;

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
        lv_init();
        lv_display_t *display = denver_lvgl_attach();
        if (display && lyra_gui_start(display) == ESP_OK) {
            lyra_denver_begin_loop(0);
            while (!lyra_denver_step()) {
                // A long redraw has already crossed a tick. Check touch
                // again immediately instead of waiting for one more.
                if (!denver_step_diag.last_total_ms)
                    denver_idle_tick();
            }
        }
        if (denver_state_enabled() && !card_removed && denver_sd_controller_ready())
            lyra_denver_save_state();
        lyra::audio::stop_and_wait(0);
        denver_lvgl_detach();
        lv_deinit();
    }
    if (media_ready)
        lyra::media::shutdown();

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
    checkpoint(2);
    lyra_denver_catalog_poll();
    // Write the completed index during idle time, or on exit if playback
    // spans the rest of the session.
    if (installed_launch && denver_sd_controller_ready() &&
        lyra_denver_library_needs_save() && !lyra::audio::status().playing)
        library_save_result = lyra_denver_save_library();
    checkpoint(3);
    const int volume = denver_volume_button(poll_stock_keys);
    if (volume)
        lyra_gui_platform_volume(volume);

    if (denver_power_button(false)) {
        denver_screen_set_blanked(!denver_screen_is_blanked());
        if (denver_screen_is_blanked()) {
            denver_spectrum_set_active(false);
        }
    }
    checkpoint(4);
    lv_timer_handler();
    checkpoint(5);
    denver_lvgl_dispatch_swipe();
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
    const uint32_t now = denver_ticks();
    if (now - last_check >= 250) {
        last_check = now;
        if (lyra::media::track_count()) outcome |= indexed_music;
        if (!(outcome & audio_played)) {
            const auto audio = lyra::audio::status();
            if (audio.playing && !audio.paused && audio.position_ms >= 2000)
                outcome |= audio_played;
        }
    }
    return 0;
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
        "Build: LY35 | Uptime: %us | Steps: %u\n"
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
    constexpr char signature[] = "=== LYRA DENVER PERFORMANCE LOG ===";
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
    library_save_result = lyra_denver_save_library();
    const esp_err_t queue = lyra_gui_platform_save_queue();
    const esp_err_t catalog = lyra::media::save_catalog_state();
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
    if (denver_runtime_run(run_application) != 0) {
        outcome |= runtime_abort;
        denver_wav_stop();
        denver_mp3_stop();
        lyra::media::shutdown();
        denver_lvgl_abandon();
    }
    if (installed_launch) denver_sd_slow_clock_end();
    denver_runtime_cleanup();
    if (installed_launch && denver_screen_is_blanked())
        denver_screen_set_blanked(false);
    return lyra_denver_result();
}

#include "lyra_audio.h"
#include "lyra_denver_audio.h"
#include "denver_audio.h"
#include "denver_board.h"
#include "denver_state.h"
#include "denver_wav.h"

#include <string.h>

extern "C" {
struct {
    uint32_t attempts, position_ms, format, paused, result, landed_ms;
} lyra_denver_seek_report;
}

namespace lyra::audio {
namespace {
Status current{};
uint32_t started;
uint32_t position_at_start;
// Denver's DAC adapter already scales 100% to the stock maximum of 90.
uint8_t limit = kMaximumVolumePercent;
uint8_t transition_gain = 100;
int16_t replay_gain;
bool wav_playback;

uint8_t output_volume()
{
    // Fixed-point approximation of a 0.1 dB step, capped at Lyra's limit.
    uint32_t scaled = static_cast<uint32_t>(current.volume_percent) * 256;
    for (int i = 0; i > replay_gain && scaled; --i)
        scaled = (scaled * 253) >> 8;
    const uint32_t maximum = static_cast<uint32_t>(limit) * 256;
    for (int i = 0; i < replay_gain && scaled < maximum; ++i)
        scaled = (scaled * 259 + 255) >> 8;
    if (scaled > maximum)
        scaled = maximum;
    return static_cast<uint8_t>((scaled * transition_gain + 12800) / 25600);
}

void apply_volume()
{
    if (wav_playback)
        denver_wav_set_volume(output_volume());
    else
        denver_mp3_set_volume(output_volume());
}

void update_position()
{
    if (!current.playing || current.paused)
        return;
    const uint32_t played_ms = wav_playback ? denver_ticks() - started : denver_mp3_position_ms();
    const uint32_t position = played_ms <= UINT32_MAX - position_at_start
        ? position_at_start + played_ms : UINT32_MAX;
    current.position_ms = current.duration_ms && position > current.duration_ms
        ? current.duration_ms : position;
}

bool is_mp3(const char *name, size_t length)
{
    if (length < 4)
        return false;
    const char *ext = name + length - 4;
    return ext[0] == '.' && (ext[1] == 'm' || ext[1] == 'M') &&
           (ext[2] == 'p' || ext[2] == 'P') && ext[3] == '3';
}
}  // namespace

esp_err_t init()
{
    if (!current.initialized) {
        current = {};
        current.initialized = true;
        current.volume_percent = 20; // safe comfortable starting level on Denver DAC
        denver_state_load_volume(current.volume_percent, limit);
        current.playback_speed_permille = kDefaultPlaybackSpeedPermille;
    }
    return ESP_OK;
}

esp_err_t play(const char *path)
{
    return play_from_position(path, 0, false);
}

esp_err_t play_from_position(const char *path, uint32_t position_ms, bool paused)
{
    constexpr char prefix[] = "/sdcard/";
    if (!current.initialized)
        return ESP_ERR_INVALID_STATE;
    if (!path || strncmp(path, prefix, sizeof(prefix) - 1) != 0)
        return ESP_ERR_INVALID_ARG;
    const size_t size = strlen(path);
    if (size >= sizeof(current.path))
        return ESP_ERR_INVALID_SIZE;
    const bool wav = denver_pcm_format(path) != nullptr;
    if (!wav && !is_mp3(path, size))
        return ESP_ERR_NOT_SUPPORTED;

    char requested[kMaxPath];
    memcpy(requested, path, size + 1);
    stop();
    const char *relative = requested + sizeof(prefix) - 1;
    while (*relative == '/')
        ++relative;
    const char *base = strrchr(relative, '/');
    denver_log_event("PLAY_PRE", base ? base + 1 : relative, false);
    uint32_t duration = 0;
    if (!(wav ? denver_wav_start(relative, position_ms, output_volume(), &duration, paused)
              : denver_mp3_start(relative, paused ? 0 : output_volume()))) {
        current.last_error = ESP_FAIL;
        denver_log_event("PLAY_ERR", base ? base + 1 : relative, true);
        return ESP_FAIL;
    }
    memcpy(current.path, requested, size + 1);
    current.playing = true;
    current.paused = paused;
    denver_log_event("PLAY_OK", wav ? "pcm" : "mp3", false);
    wav_playback = wav;
    current.sample_rate = wav ? denver_wav_sample_rate() : denver_mp3_sample_rate();
    current.channels = 1;
    current.bits_per_sample = 16;
    current.duration_ms = wav ? duration : denver_mp3_duration_ms();
    current.last_error = ESP_OK;
    ++current.playback_serial;
    if (!wav && !(position_ms ? denver_mp3_seek(&position_ms, output_volume(), paused)
                              : !paused || denver_mp3_set_paused(true, output_volume()))) {
        stop();
        current.last_error = ESP_FAIL;
        return ESP_FAIL;
    }
    current.position_ms = position_at_start = position_ms;
    started = denver_ticks();
    current.paused = paused;
    return ESP_OK;
}

esp_err_t stop()
{
    denver_wav_stop();
    denver_mp3_stop();
    wav_playback = false;
    current.playing = false;
    current.paused = false;
    current.eof = false;
    current.position_ms = 0;
    current.duration_ms = 0;
    current.sample_rate = 0;
    current.channels = 0;
    current.bits_per_sample = 0;
    current.path[0] = '\0';
    return ESP_OK;
}

esp_err_t stop_and_wait(uint32_t)
{
    return stop();
}

esp_err_t toggle_pause()
{
    if (!current.playing)
        return ESP_ERR_INVALID_STATE;
    update_position();
    const bool paused = !current.paused;
    if (wav_playback) {
        if (!denver_wav_set_paused(paused, output_volume()))
            return ESP_FAIL;
    } else if (!denver_mp3_set_paused(paused, output_volume()))
        return ESP_FAIL;
    if (wav_playback && !paused) {
        position_at_start = current.position_ms;
        started = denver_ticks();
    }
    current.paused = paused;
    return ESP_OK;
}

static esp_err_t seek_stream(uint32_t position_ms)
{
    if (!current.playing)
        return ESP_ERR_INVALID_STATE;
    if (position_ms > current.duration_ms)
        return ESP_ERR_INVALID_ARG;
    const bool success = wav_playback
        ? denver_wav_seek(position_ms, output_volume())
        : denver_mp3_seek(&position_ms, output_volume(), current.paused);
    if (!success) {
        if (wav_playback || !denver_mp3_sample_rate())
            stop();
        current.last_error = ESP_FAIL;
        return ESP_FAIL;
    }
    position_at_start = current.position_ms = position_ms;
    started = denver_ticks();
    current.last_error = ESP_OK;
    return ESP_OK;
}

esp_err_t seek(uint32_t position_ms)
{
    ++lyra_denver_seek_report.attempts;
    lyra_denver_seek_report.position_ms = position_ms;
    const char *format = denver_pcm_format(current.path);
    lyra_denver_seek_report.format = format ? (*format == 'M' ? 4 : *format == 'F' ? 3 : *format == 'A' ? 2 : 1) : 0;
    lyra_denver_seek_report.paused = current.paused;
    const esp_err_t result = seek_stream(position_ms);
    lyra_denver_seek_report.result = static_cast<uint32_t>(result);
    lyra_denver_seek_report.landed_ms = current.position_ms;
    return result;
}

esp_err_t set_volume(uint8_t value)
{
    current.volume_percent = value < limit ? value : limit;
    apply_volume();
    return ESP_OK;
}

uint8_t maximum_volume_percent()
{
    return limit;
}

esp_err_t set_maximum_volume_percent(uint8_t value)
{
    if (value == 0 || value > kMaximumVolumePercent)
        return ESP_ERR_INVALID_ARG;
    limit = value;
    return set_volume(current.volume_percent);
}

esp_err_t set_transition_gain(uint8_t value)
{
    if (value > 100)
        return ESP_ERR_INVALID_ARG;
    transition_gain = value;
    apply_volume();
    return ESP_OK;
}

esp_err_t set_replay_gain_adjustment(int16_t tenths_db)
{
    replay_gain = tenths_db < -600 ? -600 : tenths_db > 600 ? 600 : tenths_db;
    apply_volume();
    return ESP_OK;
}

esp_err_t prepare_next(const char *path, uint32_t, uint32_t, uint32_t, int16_t, bool)
{
    return path ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

esp_err_t set_playback_speed(uint16_t speed)
{
    return speed == kDefaultPlaybackSpeedPermille ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
}

esp_err_t set_equalizer(const EqualizerSettings &)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t set_speaker_output_enabled(bool enabled)
{
    // Denver's stock DAC routes the speaker and jack as one output.
    return enabled ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
}

esp_err_t play_timer_alarm() { return ESP_OK; }
esp_err_t save_volume()
{
    denver_state_save_volume(current.volume_percent, limit);
    return ESP_OK;
}

esp_err_t save_maximum_volume() { return save_volume(); }

uint32_t probe_duration_ms(const char *path)
{
    return path && strcmp(path, current.path) == 0 ? current.duration_ms : 0;
}

Status status()
{
    update_position();
    return current;
}

Diagnostics diagnostics()
{
    Diagnostics out{};
    out.output_sample_rate = current.sample_rate;
    return out;
}

void poll_denver(bool drawing)
{
    if (!current.playing || current.paused ||
        (drawing && (denver_debug_flags & DENVER_DEBUG_NO_DRAW_REFILL)))
        return;
    update_position();
    if (!current.duration_ms && !wav_playback) {
        current.duration_ms = denver_mp3_duration_ms();
    }
    const bool active = wav_playback ?
        (drawing ? denver_wav_service_during_draw() : denver_wav_service()) :
        (drawing ? denver_mp3_service_during_draw() : denver_mp3_service());
    if (!active) {
        current.playing = false;
        current.eof = true;
    }
}
}  // namespace lyra::audio

void lyra_denver_audio_poll()
{
    lyra::audio::poll_denver(false);
}

void lyra_denver_audio_poll_during_draw()
{
    lyra::audio::poll_denver(true);
}

void lyra_denver_audio_poll_during_layout()
{
    static uint32_t last;
    const uint32_t now = denver_ticks();
    if (now - last >= 20) {
        last = now;
        lyra_denver_audio_poll_during_draw();
        denver_step_diag.layout_audio_ms += denver_ticks() - now;
    }
}

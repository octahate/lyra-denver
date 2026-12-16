#ifndef LYRA_DENVER_AUDIO_H
#define LYRA_DENVER_AUDIO_H

#include <stdbool.h>
#include <stdint.h>

enum {
    DENVER_MP3_RING_FULL = 16,
    DENVER_MP3_RING_COMPACT = 4,
    DENVER_MP3_RING_MIN = 2,
    DENVER_MP3_FRAME_BYTES = 2304,
    // Stock allocations rounded to 64 bytes: one frame, decoder context, input.
    DENVER_MP3_FIXED_BYTES = 2304 + 29952 + 8192,
    DENVER_MP3_FULL_BYTES = DENVER_MP3_FIXED_BYTES + DENVER_MP3_RING_FULL * DENVER_MP3_FRAME_BYTES,
    DENVER_MP3_COMPACT_BYTES = DENVER_MP3_FIXED_BYTES + DENVER_MP3_RING_COMPACT * DENVER_MP3_FRAME_BYTES,
};

#ifdef __cplusplus
extern "C" {
#endif

struct denver_mp3_diagnostics {
    uint8_t last_start_failure;
    uint8_t empty_refills;
    uint16_t longest_service_gap_ms;
};

enum { DENVER_DEBUG_TRACE = 1, DENVER_DEBUG_NO_DRAW_REFILL = 2 };
struct denver_audio_trace {
    uint32_t mp3_slots, pcm_buffer_bytes, refill_count, refill_max_ms, pcm_underruns, pcm_start_failure;
};
extern volatile struct denver_audio_trace denver_audio_trace;
struct denver_mp3_start_trace {
    uint32_t heap_bytes, attempts, init_result, stock_status, stock_callback;
};
extern volatile struct denver_mp3_start_trace denver_mp3_start_trace;
extern unsigned denver_debug_flags;
unsigned denver_set_debug_flags(unsigned flags);
void denver_audio_trace_refill(uint32_t started);
unsigned denver_dac_gain(uint8_t volume);
void denver_dac_ramp(unsigned target_gain);

// Use a path on Denver's physical SD card and Lyra's effective volume.
bool denver_mp3_start(const char *path, uint8_t volume_percent);
// On success, replace the requested time with the estimated aligned position.
bool denver_mp3_seek(uint32_t *position_ms, uint8_t volume_percent, bool paused);
// Call periodically from the app loop. False means playback ended.
bool denver_mp3_service(void);
bool denver_mp3_service_during_draw(void);
bool denver_mp3_set_paused(bool paused, uint8_t volume_percent);
uint32_t denver_mp3_duration_ms(void);
uint32_t denver_mp3_position_ms(void);
uint32_t denver_mp3_sample_rate(void);
void denver_mp3_set_volume(uint8_t volume_percent);
void denver_mp3_stop(void);
struct denver_mp3_diagnostics denver_mp3_read_diagnostics(void);

#ifdef __cplusplus
}
#endif

#endif

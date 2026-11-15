#ifndef DENVER_SPECTRUM_H
#define DENVER_SPECTRUM_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    DENVER_SPECTRUM_BANDS = 4
};

// Enable/disable spectrum analysis so it stays 100% dormant when not on the visualizer screen
void denver_spectrum_set_active(bool active);
bool denver_spectrum_is_active(void);

// Feed decoded 16-bit PCM stereo samples from the audio pipeline (no-op if not active)
void denver_spectrum_feed_pcm16(const int16_t *samples, size_t count);

// Read current band levels (0..100) and peak levels (0..100) for GUI rendering
void denver_spectrum_get_bands(uint8_t *bands, uint8_t *peaks, size_t num_bands);

// Reset spectrum levels to 0 (e.g. on song stop/pause)
void denver_spectrum_reset(void);

#ifdef __cplusplus
}
#endif

#endif // DENVER_SPECTRUM_H

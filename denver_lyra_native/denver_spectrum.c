#include "denver_spectrum.h"
#include <string.h>

static uint8_t s_bands[DENVER_SPECTRUM_BANDS];
static uint8_t s_peaks[DENVER_SPECTRUM_BANDS];
static uint32_t s_feed_count;
static bool s_active = false;

void denver_spectrum_set_active(bool active)
{
    s_active = active;
    if (!active) {
        memset(s_bands, 0, sizeof(s_bands));
        memset(s_peaks, 0, sizeof(s_peaks));
        s_feed_count = 0;
    }
}

bool denver_spectrum_is_active(void)
{
    return s_active;
}

static inline uint32_t isqrt16(uint32_t n)
{
    uint32_t c = 0x4000;
    uint32_t g = 0;
    while (c != 0) {
        if (n >= (g + c)) {
            n -= (g + c);
            g = (g >> 1) + c;
        } else {
            g >>= 1;
        }
        c >>= 2;
    }
    return g;
}

void denver_spectrum_reset(void)
{
    memset(s_bands, 0, sizeof(s_bands));
    memset(s_peaks, 0, sizeof(s_peaks));
    s_feed_count = 0;
}

void denver_spectrum_feed_pcm16(const int16_t *samples, size_t count)
{
    // If visualizer is not currently displayed on screen, exit immediately (0 CPU overhead)
    if (!s_active || !samples || count < 32) return;

    // Subsample 1 out of every 16 audio frames (~2.4 DSP calculations/sec)
    if ((++s_feed_count & 15) != 0) return;

    // Analyze 32 mono samples
    int32_t mono[32];
    for (size_t i = 0; i < 32; ++i) {
        int32_t l = samples[i * 2];
        int32_t r = samples[i * 2 + 1];
        mono[i] = (l + r) / 2;
    }

    // Band 0: Deep Sub-bass (average magnitude)
    int32_t e0 = 0;
    for (size_t i = 0; i < 32; ++i) {
        int32_t v = mono[i] < 0 ? -mono[i] : mono[i];
        e0 += v;
    }
    e0 >>= 5; // divide by 32

    // Band 1: Bass (step 6 difference)
    int32_t e1 = 0;
    for (size_t i = 6; i < 32; ++i) {
        int32_t d = mono[i] - mono[i - 6];
        e1 += d < 0 ? -d : d;
    }
    e1 /= 26;

    // Band 2: Low-Mid (step 4 difference)
    int32_t e2 = 0;
    for (size_t i = 4; i < 32; ++i) {
        int32_t d = mono[i] - mono[i - 4];
        e2 += d < 0 ? -d : d;
    }
    e2 /= 28;

    // Band 3: Mid (step 3 difference)
    int32_t e3 = 0;
    for (size_t i = 3; i < 32; ++i) {
        int32_t d = mono[i] - mono[i - 3];
        e3 += d < 0 ? -d : d;
    }
    e3 /= 29;

    // Band 4: High-Mid (step 2 difference)
    int32_t e4 = 0;
    for (size_t i = 2; i < 32; ++i) {
        int32_t d = mono[i] - mono[i - 2];
        e4 += d < 0 ? -d : d;
    }
    e4 /= 30;

    // Band 5: Presence (step 1 difference)
    int32_t e5 = 0;
    for (size_t i = 1; i < 32; ++i) {
        int32_t d = mono[i] - mono[i - 1];
        e5 += d < 0 ? -d : d;
    }
    e5 /= 31;

    // Band 6: Brilliance (curvature: second difference step 1)
    int32_t e6 = 0;
    for (size_t i = 2; i < 32; ++i) {
        int32_t d = mono[i] - 2 * mono[i - 1] + mono[i - 2];
        e6 += d < 0 ? -d : d;
    }
    e6 /= 30;

    // Band 7: High Air (third difference: alternating high-pass)
    int32_t e7 = 0;
    for (size_t i = 3; i < 32; ++i) {
        int32_t d = mono[i] - 3 * mono[i - 1] + 3 * mono[i - 2] - mono[i - 3];
        e7 += d < 0 ? -d : d;
    }
    e7 /= 58;

    const int32_t raw[DENVER_SPECTRUM_BANDS] = {
        (e0 + e1) / 2,
        (e2 + e3) / 2,
        (e4 + e5) / 2,
        (e6 + e7) / 2
    };
    static const uint8_t kEmphasis[DENVER_SPECTRUM_BANDS] = {18, 20, 26, 38};

    for (size_t i = 0; i < DENVER_SPECTRUM_BANDS; ++i) {
        int32_t scaled = (raw[i] * (int32_t)kEmphasis[i]) >> 4;
        if (scaled > 32767) scaled = 32767;
        if (scaled < 0) scaled = 0;

        uint32_t root = isqrt16((uint32_t)scaled);
        int32_t target = (root * 88) / 181;
        if (target > 88) target = 88;

        if (target > s_bands[i]) {
            s_bands[i] = (uint8_t)((s_bands[i] + target * 3) / 4);
        } else {
            s_bands[i] = (uint8_t)((s_bands[i] * 3 + target) / 4);
        }

        if (s_bands[i] > s_peaks[i]) {
            s_peaks[i] = s_bands[i];
        }
    }
}

void denver_spectrum_get_bands(uint8_t *bands, uint8_t *peaks, size_t num_bands)
{
    const size_t limit = num_bands < DENVER_SPECTRUM_BANDS ? num_bands : DENVER_SPECTRUM_BANDS;
    for (size_t i = 0; i < limit; ++i) {
        if (bands) bands[i] = s_bands[i];
        if (peaks) peaks[i] = s_peaks[i];

        // Frame decay at ~8-10 FPS
        if (s_bands[i] >= 10) s_bands[i] -= 10;
        else s_bands[i] = 0;

        if (s_peaks[i] >= 6) s_peaks[i] -= 6;
        else s_peaks[i] = 0;
    }
    for (size_t i = limit; i < num_bands; ++i) {
        if (bands) bands[i] = 0;
        if (peaks) peaks[i] = 0;
    }
}

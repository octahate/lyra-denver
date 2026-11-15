#include "denver_equalizer.h"

#include <string.h>

enum { ONE = 1 << 30, RAMP_SAMPLES = 128, SIGNAL_LIMIT = 1 << 27 };

struct trig {
    int32_t alpha, twice_cos;
};

struct rate_table {
    uint32_t rate;
    struct trig bands[DENVER_EQ_BANDS];
};

// Q30 values for sin(2*pi*f/rate)/2 and 2*cos(2*pi*f/rate).
// Frequencies are Lyra's 60, 250, 1000, 4000 and 16000 Hz, with Q = 1.
// Lyra bypasses a band when its center is at or above 45% of the rate.
static const struct rate_table rates[] = {
    {8000, {{25290083, 2145099673}, {104738319, 2106220352}, {379625062, 1518500250}, {0, 0}, {0, 0}}},
    {11025, {{18354297, 2146228304}, {76232619, 2125724211}, {289669100, 1808080480}, {407556002, -1397875423}, {0, 0}}},
    {12000, {{16863523, 2146423994}, {70075716, 2129111628}, {268435456, 1859775393}, {464943848, -1073741824}, {0, 0}}},
    {16000, {{12648552, 2146887571}, {52622552, 2137142927}, {205451603, 1984016189}, {536870912, 0}, {0, 0}}},
    {22050, {{9178490, 2147169789}, {38213232, 2142036881}, {150920380, 2060886858}, {487775583, 897154224}, {0, 0}}},
    {24000, {{8432802, 2147218718}, {35113038, 2142885721}, {138952417, 2074309917}, {464943848, 1073741824}, {0, 0}}},
    {32000, {{6324715, 2147334624}, {26343007, 2144896910}, {104738319, 2106220352}, {379625062, 1518500250}, {0, 0}}},
    {44100, {{4589413, 2147405182}, {19118743, 2146121524}, {76232619, 2125724211}, {289669100, 1808080480}, {407556002, -1397875423}}},
    {48000, {{4216531, 2147417415}, {17565924, 2146333858}, {70075716, 2129111628}, {268435456, 1859775393}, {464943848, -1073741824}}},
};

struct filter {
    int32_t gain, feedback_one, feedback_two;
    int32_t x1, x2, d1, d2;
};

static struct filter filters[DENVER_EQ_BANDS];
int16_t denver_eq_gains[DENVER_EQ_BANDS];
static uint32_t configured_rate;
static unsigned active_bands, ramp;
static bool enabled;

bool denver_eq_set(const int16_t gains[DENVER_EQ_BANDS])
{
    bool nonflat = false;
    for (unsigned i = 0; i < DENVER_EQ_BANDS; ++i) {
        if (gains[i] < -60 || gains[i] > 60)
            return false;
        nonflat |= gains[i] != 0;
    }
    if (memcmp(denver_eq_gains, gains, sizeof(denver_eq_gains))) {
        memcpy(denver_eq_gains, gains, sizeof(denver_eq_gains));
        enabled = nonflat;
        denver_eq_reset();
    }
    return true;
}

void denver_eq_reset(void)
{
    configured_rate = 0;
    active_bands = 0;
}

static void configure(uint32_t rate)
{
    if (configured_rate == rate)
        return;
    configured_rate = rate;
    active_bands = ramp = 0;
    const struct trig *bands = NULL;
    for (unsigned i = 0; i < sizeof(rates) / sizeof(rates[0]); ++i) {
        if (rates[i].rate == rate) {
            bands = rates[i].bands;
            break;
        }
    }
    if (!bands)
        return;
    for (unsigned i = 0; i < DENVER_EQ_BANDS; ++i) {
        if (!denver_eq_gains[i] || !bands[i].alpha)
            continue;
        const int gain = denver_eq_gains[i];
        const unsigned steps = gain < 0 ? -gain : gain;
        // The gain uses A = 10^(tenths_dB/400). One step is 16874072 in Q24.
        uint32_t amplitude = 1 << 24;
        for (unsigned j = 0; j < steps; ++j)
            amplitude = (uint32_t)(((uint64_t)amplitude * 16874072 + (1 << 23)) >> 24);
        const int64_t alpha = bands[i].alpha;
        int64_t boost = (alpha * amplitude) >> 24;
        int64_t cut = (alpha << 24) / amplitude;
        if (gain < 0) {
            const int64_t swap = boost;
            boost = cut;
            cut = swap;
        }
        const int64_t a0 = ONE + cut;
        filters[active_bands++] = (struct filter){
            .gain = (int32_t)((boost - cut) * ONE / a0),
            .feedback_one = (int32_t)((int64_t)bands[i].twice_cos * ONE / a0),
            .feedback_two = (int32_t)((cut - ONE) * ONE / a0),
        };
    }
}

static int32_t clip(int32_t value, int32_t limit)
{
    return value < -limit ? -limit : value >= limit ? limit - 1 : value;
}

static int32_t process(int32_t input)
{
    int32_t sample = input;
    for (unsigned i = 0; i < active_bands; ++i) {
        struct filter *band = &filters[i];
        // For a peaking filter b1 == a1 and b2 - a2 == -(b0 - 1).
        // Filter the difference from the dry signal using three multiplies.
        const int64_t sum = (int64_t)band->gain * (sample - band->x2) +
                            (int64_t)band->feedback_one * band->d1 +
                            (int64_t)band->feedback_two * band->d2;
        const int32_t difference = clip((int32_t)((sum + (ONE / 2)) >> 30), SIGNAL_LIMIT);
        band->x2 = band->x1;
        band->x1 = sample;
        band->d2 = band->d1;
        band->d1 = difference;
        sample = clip(sample + difference, SIGNAL_LIMIT);
    }
    if (ramp < RAMP_SAMPLES) {
        ++ramp;
        sample = input + (int32_t)(((int64_t)(sample - input) * ramp) >> 7);
    }
    return clip(sample, 1 << 23);
}

void denver_eq_pcm16(uint32_t rate, int16_t *samples, unsigned count)
{
    if (!enabled)
        return;
    configure(rate);
    if (!active_bands)
        return;
    for (unsigned i = 0; i < count; ++i)
        samples[i] = (int16_t)(process((int32_t)samples[i] * 256) >> 8);
}

void denver_eq_pcm28(uint32_t rate, int32_t *samples, unsigned count)
{
    if (!enabled)
        return;
    configure(rate);
    if (!active_bands)
        return;
    for (unsigned i = 0; i < count; ++i)
        samples[i] = process(clip(samples[i] >> 5, 1 << 23)) * 32;
}

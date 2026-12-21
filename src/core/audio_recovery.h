#ifndef N64EMU_AUDIO_RECOVERY_H
#define N64EMU_AUDIO_RECOVERY_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Extend short stereo blocks by overlapping similar sections. The source
 * sample rate stays fixed. Carry demand across callbacks and ring wraps. */
static inline size_t audio_recovery_lag(const int16_t *pcm, size_t frames,
                                       unsigned rate, double demand, double *credit)
{
    if (demand <= 0) {
        *credit = 0;
        return 0;
    }
    const size_t overlap = rate * 4 / 1000;
    const size_t minimum = rate * 5 / 1000;
    const size_t maximum = rate * 12 / 1000;
    const size_t radius = rate * 3 / 1000;
    *credit += frames * (demand > 0.75 ? 0.75 : demand);
    if (*credit > maximum + radius) *credit = (double)(maximum + radius);
    if (frames < minimum + overlap || *credit < minimum) return 0;

    const size_t limit = frames - overlap < maximum ? frames - overlap : maximum;
    const size_t target = *credit < limit ? (size_t)*credit : limit;
    size_t lag = target;
    uint64_t best = UINT64_MAX;
    /* Search both channels together, sampling error at roughly 12 kHz
     * while retaining full sample resolution for the splice position. */
    const unsigned stride = rate < 12000 ? 1 : rate / 12000;
    for (size_t step = 0; step <= 2 * radius && best; ++step) {
        const size_t n = step & 1 ? target - (step + 1) / 2 : target + step / 2;
        if (n < minimum || n > limit) continue;
        uint64_t error = 0;
        for (size_t i = 0; i < overlap; i += stride) {
            for (unsigned ch = 0; ch < 2; ++ch) {
                const int64_t d = pcm[2 * (i + n) + ch] - pcm[2 * i + ch];
                error += d * d;
            }
            if (error >= best) break;
        }
        if (error < best) {
            best = error;
            lag = n;
        }
    }
    *credit -= lag;
    return lag;
}

/* Output holds frames + lag stereo pairs. */
static inline void audio_recovery_render(int16_t *out, const int16_t *pcm,
                                         size_t frames, unsigned rate, size_t lag)
{
    const size_t overlap = rate * 4 / 1000;
    memcpy(out, pcm, lag * 2 * sizeof(*pcm));
    for (size_t i = 0; i < overlap; ++i) {
        for (unsigned ch = 0; ch < 2; ++ch) {
            const int a = pcm[2 * (lag + i) + ch];
            const int b = pcm[2 * i + ch];
            out[2 * (lag + i) + ch] = (int16_t)((a * (int)(overlap - i) + b * (int)i) / (int)overlap);
        }
    }
    memcpy(out + 2 * (lag + overlap), pcm + 2 * overlap, 2 * (frames - overlap) * sizeof(*pcm));
}
#endif

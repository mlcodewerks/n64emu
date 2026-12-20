#ifndef N64EMU_DIV_WORD_H
#define N64EMU_DIV_WORD_H

#include <stdint.h>

/* Signed word DIV takes its signs from bit 31, but the divisor feeds
 * the full divider. For non-sign-extended divisors reproduce the 67-bit
 * non-restoring shift/add steps. Pack HI:LO for both native ABIs. */
static inline uint64_t r4300_div_word(uint32_t n, uint64_t d)
{
    uint32_t q;
    if (!d) {
        q = (int32_t)n < 0 ? 1 : UINT32_MAX;
    } else if (d == (uint64_t)(int64_t)(int32_t)d) {
        q = (uint32_t)((int64_t)(int32_t)n / (int32_t)d);
    } else {
        uint32_t bits = (int32_t)n < 0 ? 0u - n : n;
        uint64_t magnitude = (int32_t)d < 0 ? 0 - d : d;
        unsigned extension = (magnitude >> 63) ? 7 : 0;
        uint64_t low = 0;
        unsigned top = 0, take = 1;
        q = 0;
        for (unsigned i = 0; i < 32; ++i) {
            top = ((top << 1) | (unsigned)(low >> 63)) & 7;
            low = (low << 1) | (bits >> 31);
            bits <<= 1;
            if (take) {
                top += 7 - extension + (low >= magnitude);
                low -= magnitude;
            } else {
                low += magnitude;
                top += extension + (low < magnitude);
            }
            take = top >> 3;
            q = (q << 1) | take;
        }
        if ((n ^ d) & 0x80000000u) q = 0u - q;
    }
    return ((uint64_t)(n - q * (uint32_t)d) << 32) | q;
}

#endif

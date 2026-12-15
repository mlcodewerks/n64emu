#ifndef N64EMU_RCP_DIAGNOSTICS_H
#define N64EMU_RCP_DIAGNOSTICS_H

#include <stdint.h>

/* IMEM and TMEM have the same tester, with four and eight parallel banks.
 * No interrupt is generated. Resolve the sticky result on register access. */
struct rcp_bist
{
    int64_t deadline;
    uint32_t pending;
};

static inline void rcp_bist_update(struct rcp_bist* test, uint32_t* reg, int64_t now)
{
    if (test->pending && now >= test->deadline) {
        *reg |= test->pending;
        test->pending = 0;
    }
}

static inline void rcp_bist_write(struct rcp_bist* test, uint32_t* reg, int64_t now,
    unsigned banks, uint32_t value, uint32_t mask)
{
    rcp_bist_update(test, reg, now);
    const uint32_t control = ((*reg & ~mask) | (value & mask)) & 3;
    const int check = (*reg ^ control) & 1;
    const int start = ~*reg & control & 2;
    /* CLEAR resets the result latches, not the edge detectors. Dropping
     * CHECK while clearing starts the complementary forced-failure test. */
    *reg = ((value & mask & 4) ? 0 : *reg & ~3u) | control;
    if (check || start) {
        /* Each bank walks 32 Kbits / banks. The first three passes take
         * 1+2+1 clocks per bit. All 18 passes take 10+4*2+4*3 clocks. */
        const unsigned clocks = (32768 / banks) * (check ? 4 : 30);
        test->deadline = now + clocks * 3 / 4;
        test->pending = 4 | (check ? ((1u << banks) - 1) << 3 : 0);
    }
}

/* VI and DPS both expose 32 diagnostic rows of 64 data + 8 hidden bits.
 * The low two address bits select a staging word or the commit strobe.
 * The remaining five bits select a row (including the bank). */
struct rcp_span_buffer
{
    uint32_t staged[3];
    uint32_t rows[32][3];
};

static inline uint32_t rcp_span_read(const struct rcp_span_buffer* buf, unsigned addr)
{
    const unsigned word = addr & 3;
    return word == 3 ? 0 : buf->rows[(addr >> 2) & 31][word];
}

static inline void rcp_span_write(struct rcp_span_buffer* buf, unsigned addr,
    uint32_t value, uint32_t mask, int enabled)
{
    const unsigned word = addr & 3;
    if (word == 3) {
        if (enabled && mask)
            for (unsigned i = 0; i < 3; ++i)
                buf->rows[(addr >> 2) & 31][i] = buf->staged[i];
    } else {
        if (word == 2) mask &= 0xff;
        buf->staged[word] = (buf->staged[word] & ~mask) | (value & mask);
    }
}

#endif

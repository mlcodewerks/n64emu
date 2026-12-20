#ifndef N64EMU_RCP_H
#define N64EMU_RCP_H


#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include "core/types.h"
#include "osal/preproc.h"
#include "diagnostics.h"

struct mi_controller;
struct ri_controller;
struct vi_controller;
struct audio_out_backend_interface;

enum ai_registers
{
    AI_DRAM_ADDR_REG,
    AI_LEN_REG,
    AI_CONTROL_REG,
    AI_STATUS_REG,
    AI_DACRATE_REG,
    AI_BITRATE_REG,
    AI_REGS_COUNT
};

/* The DAC clocks the two stereo halves symmetrically. The low bit
 * reads back as written but adjacent even/odd rates share a period. */
static inline unsigned ai_dac_period(uint32_t rate)
{
#ifdef N64EMU_USF
    return rate + 1u;
#else
    return (rate | 1u) + 1u;
#endif
}

struct ai_dma
{
    uint32_t address;
    uint32_t length;
    unsigned int duration;
};

enum { AI_DMA_FIFO_SIZE = 2 };

struct ai_controller
{
    uint32_t regs[AI_REGS_COUNT];
    struct ai_dma fifo[AI_DMA_FIFO_SIZE];
    unsigned int samples_format_changed;
    uint32_t last_read;
    uint32_t delayed_carry;
    /* Monotonic video-clock time; CP0 COUNT writes must not move the DAC. */
    int64_t dma_start_clock;
    int64_t idle_clock;
    uint32_t idle_phase;
#ifndef N64EMU_USF
    /* Two RDRAM beats can be staged ahead of DAC playback. */
    uint32_t fetched, prefetch[4];
    uint32_t samples[1024];
    unsigned sample_count;
#endif

    struct mi_controller* mi;
    struct ri_controller* ri;
    struct vi_controller* vi;

    void* aout;
    const struct audio_out_backend_interface* iaout;
};

static osal_inline uint32_t ai_reg(uint32_t address)
{
    return (address & 0x1f) >> 2;
}

void init_ai(struct ai_controller* ai,
             struct mi_controller* mi,
             struct ri_controller* ri,
             struct vi_controller* vi,
             void* aout,
             const struct audio_out_backend_interface* iaout);

void poweron_ai(struct ai_controller* ai);

void read_ai_regs(void* opaque, uint32_t address, uint32_t* value);
void write_ai_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void ai_end_of_dma_event(void* opaque);
void ai_fetch_event(void* opaque);
void ai_flush_samples(struct ai_controller* ai);
void ai_rebase_timing(struct ai_controller* ai);
void ai_restore_fetch(struct ai_controller* ai);

struct r4300_core;

enum mi_registers
{
    MI_INIT_MODE_REG,
    MI_VERSION_REG,
    MI_INTR_REG,
    MI_INTR_MASK_REG,
    MI_REGS_COUNT
};


enum mi_intr
{
    MI_INTR_SP = 0x01,
    MI_INTR_SI = 0x02,
    MI_INTR_AI = 0x04,
    MI_INTR_VI = 0x08,
    MI_INTR_PI = 0x10,
    MI_INTR_DP = 0x20
};

struct mi_controller
{
    uint32_t regs[MI_REGS_COUNT];
    int ique;

    struct r4300_core* r4300;
};

static osal_inline uint32_t mi_reg(const struct mi_controller* mi, uint32_t address)
{
    /* The N64 decodes two register bits. The iQue has an extended map. */
    return (address & (mi->ique ? 0xffff : 0xf)) >> 2;
}

void init_mi(struct mi_controller* mi, struct r4300_core* r4300);
void poweron_mi(struct mi_controller* mi);

void read_mi_regs(void* opaque, uint32_t address, uint32_t* value);
void write_mi_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void raise_rcp_interrupt(struct mi_controller* mi, uint32_t mi_intr);
void signal_rcp_interrupt(struct mi_controller* mi, uint32_t mi_intr);
void clear_rcp_interrupt(struct mi_controller* mi, uint32_t mi_intr);

struct cart;
struct dd_controller;
struct mi_controller;
struct ri_controller;
struct rdp_core;

enum pi_registers
{
    PI_DRAM_ADDR_REG,
    PI_CART_ADDR_REG,
    PI_RD_LEN_REG,
    PI_WR_LEN_REG,
    PI_STATUS_REG,
    PI_BSD_DOM1_LAT_REG,
    PI_BSD_DOM1_PWD_REG,
    PI_BSD_DOM1_PGS_REG,
    PI_BSD_DOM1_RLS_REG,
    PI_BSD_DOM2_LAT_REG,
    PI_BSD_DOM2_PWD_REG,
    PI_BSD_DOM2_PGS_REG,
    PI_BSD_DOM2_RLS_REG,
    PI_REGS_COUNT
};

enum
{
    /* PI_STATUS - read */
    PI_STATUS_DMA_BUSY  = 0x01,
    PI_STATUS_IO_BUSY   = 0x02,
    PI_STATUS_ERROR     = 0x04,
    PI_STATUS_INTERRUPT = 0x08,

    /* PI_STATUS - write */
    PI_STATUS_RESET     = 0x01,
    PI_STATUS_CLR_INTR  = 0x02
};

struct pi_dma_handler
{
    unsigned int (*dma_read)(void* opaque, const uint8_t* dram, uint32_t dram_addr, uint32_t cart_addr, uint32_t length);
    unsigned int (*dma_write)(void* opaque, uint8_t* dram, uint32_t dram_addr, uint32_t cart_addr,
                              uint32_t length, uint32_t source_offset);
};

typedef void (*pi_dma_handler_getter)(struct cart* cart, struct dd_controller* dd, uint32_t address, void** opaque, const struct pi_dma_handler** handler);

enum pi_dma_dir { PI_NO_DMA, PI_DMA_TO_CART, PI_DMA_TO_RDRAM };

struct pi_controller
{
    uint32_t regs[PI_REGS_COUNT];
    int64_t short_dma_clock;
    uint8_t pending_dma;
    uint8_t write_length_lane;

    pi_dma_handler_getter get_pi_dma_handler;

    struct cart* cart;
    struct dd_controller* dd;
    struct mi_controller* mi;
    struct ri_controller* ri;
    struct rdp_core* dp;
};

static osal_inline uint32_t pi_reg(uint32_t address)
{
    return (address & 0x3f) >> 2;
}



void init_pi(struct pi_controller* pi,
             pi_dma_handler_getter get_pi_dma_handler,
             struct cart* cart,
             struct dd_controller* dd,
             struct mi_controller* mi,
             struct ri_controller* ri,
             struct rdp_core* dp);

void poweron_pi(struct pi_controller* pi);

void read_pi_regs(void* opaque, uint32_t address, uint32_t* value);
void write_pi_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void pi_end_of_dma_event(void* opaque);
int validate_pi_request(struct pi_controller* pi);

struct rdram;

enum ri_registers
{
    RI_MODE_REG,
    RI_CONFIG_REG,
    RI_CURRENT_LOAD_REG,
    RI_SELECT_REG,
    RI_REFRESH_REG,
    RI_LATENCY_REG,
    RI_ERROR_REG,
    RI_WERROR_REG,
    RI_REGS_COUNT
};

struct ri_controller
{
    uint32_t regs[RI_REGS_COUNT];
    int64_t last_refresh_read;
    uint64_t deferred_line;
    uint32_t open_page[8];
    uint64_t dirty_since[8];

    struct rdram* rdram;
};

/* One open 2 KiB page per MiB bank. Changing the row writes back its
 * contents. A read of the open page retains the dirty latch. */
static osal_inline void ri_access_bank(struct ri_controller *ri, uint32_t address,
                                      int write, uint64_t clock)
{
    if (!ri || address >= 0x800000) return;
    unsigned bank = address >> 20, page = address >> 11;
    unsigned bit = 0x100u << bank;
    if (write) {
        ri->regs[RI_WERROR_REG] |= bit;
        ri->dirty_since[bank] = clock;
    } else if (ri->open_page[bank] != page)
        ri->regs[RI_WERROR_REG] &= ~bit;
    ri->open_page[bank] = page;
}

static osal_inline uint32_t ri_reg(uint32_t address)
{
    return (address & 0x1f) >> 2;
}

static osal_inline uint16_t ri_address_to_id_field(uint32_t address)
{
    /* XXX: pure guessing, need harware test */
    return (uint16_t)(((address >> 20) == 0x03f)
        ? (address & 0x0007fc00) >> 10   /* RDRAM registers id_field: [19..10] */
        : (address & 0x00f00000) >> 20); /* RDRAM memory    id_field: [23..20] */
}



void init_ri(struct ri_controller* ri, struct rdram* rdram);

void poweron_ri(struct ri_controller* ri);

void read_ri_regs(void* opaque, uint32_t address, uint32_t* value);
void write_ri_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

struct rdp_timing_bus;
void rcp_sample_rdram_bus(void *opaque, struct rdp_timing_bus *bus);

struct mi_controller;
struct ri_controller;
struct pif;

enum si_dma_dir
{
    SI_NO_DMA,
    SI_DMA_READ,
    SI_DMA_WRITE
};

enum si_registers
{
    SI_DRAM_ADDR_REG,
    SI_PIF_ADDR_RD64B_REG,
    SI_IO_WRITE_REG,
    SI_R3_REG, /* reserved */
    SI_PIF_ADDR_WR64B_REG,
    SI_IO_READ_REG,
    SI_STATUS_REG,
    SI_REGS_COUNT
};

enum
{
    /* SI_STATUS - read */
    SI_STATUS_DMA_BUSY  = 0x0001,
    SI_STATUS_IO_BUSY   = 0x0002,
    SI_STATUS_DMA_ERROR = 0x0008,
    SI_STATUS_INTERRUPT = 0x1000,
};

struct si_controller
{
    uint32_t regs[SI_REGS_COUNT];
    unsigned char dma_dir;
    unsigned char read_beat; /* 1..8 transfer data, 9 signals completion */
    uint64_t read_end_clock;
    uint64_t command_clock; /* Start of PIF processing after WR64B. */
    bool cic_challenge;
    uint32_t dma_dram_addr;

    unsigned int dma_duration;

    struct mi_controller* mi;
    struct pif* pif;
    struct ri_controller* ri;
    struct rdp_core* dp;
};

static osal_inline uint32_t si_reg(uint32_t address)
{
    return (address & 0x1f) >> 2;
}

static osal_inline void si_latch_pif_io(struct si_controller* si, uint32_t addr, uint32_t data)
{
    /* CPU PIF accesses use the same address and data latches as SI DMA. */
    si->regs[SI_PIF_ADDR_RD64B_REG] = si->regs[SI_PIF_ADDR_WR64B_REG] = addr;
    si->regs[SI_IO_WRITE_REG] = data;
}


void init_si(struct si_controller* si,
             unsigned int dma_duration,
             struct mi_controller* mi,
             struct pif* pif,
             struct ri_controller* ri,
             struct rdp_core* dp);

void poweron_si(struct si_controller* si);

void read_si_regs(void* opaque, uint32_t address, uint32_t* value);
void write_si_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void si_end_of_dma_event(void* opaque);

struct mi_controller;
struct rdp_core;

enum vi_registers
{
    VI_STATUS_REG,
    VI_ORIGIN_REG,
    VI_WIDTH_REG,
    VI_V_INTR_REG,
    VI_CURRENT_REG,
    VI_BURST_REG,
    VI_V_SYNC_REG,
    VI_H_SYNC_REG,
    VI_LEAP_REG,
    VI_H_START_REG,
    VI_V_START_REG,
    VI_V_BURST_REG,
    VI_X_SCALE_REG,
    VI_Y_SCALE_REG,
    VI_REGS_COUNT,
    /* Keep the public VI snapshot at 14 words. */
    VI_TEST_ADDR_REG = VI_REGS_COUNT,
    VI_TEST_DATA_REG
};

struct vi_controller
{
    uint32_t regs[VI_REGS_COUNT];
    unsigned int field;
    unsigned int clock;
    unsigned int expected_refresh_rate;

    /* Oscillator phase: field boundaries follow their scheduled deadlines,
     * independent of CPU interrupt-service latency or COUNT writes. */
    uint64_t field_tick_phase;
    int64_t field_start_count_clock;
    uint32_t field_ticks;
    int64_t blank_current_until;

    struct mi_controller* mi;
    struct rdp_core* dp;
    uint32_t test_addr;
    struct rcp_span_buffer span_test;
};

/* RI follows the horizontal oscillator even with scanout disabled. */
static osal_inline unsigned vi_horizontal_period(const struct vi_controller *vi)
{
    const unsigned total = vi->regs[VI_H_SYNC_REG] & 0xfff;
    return total ? total + 1 : vi->expected_refresh_rate == 50 ? 3178 : 3094;
}

static osal_inline uint64_t vi_video_ticks(const struct vi_controller *vi, uint64_t ticks)
{
    return ticks / 46875000 * vi->clock + ticks % 46875000 * vi->clock / 46875000;
}

/* Sustained transfer rates already include normal horizontal refresh.
 * Return the change in occupied bus time in Q16 for long transfers. */
static osal_inline int ri_refresh_load(const struct vi_controller *vi,
    const struct ri_controller *ri, int write, unsigned overlap)
{
    if (!vi || !vi->clock || !ri || !ri->regs[RI_REFRESH_REG]) return 0;
    unsigned reg = ri->regs[RI_REFRESH_REG];
    unsigned delay = ((reg >> (write || !(reg & 0x40000) ? 8 : 0)) & 255) + 1;
    unsigned normal = vi->expected_refresh_rate == 50 ? 3178 : 3094;
    unsigned period = vi_horizontal_period(vi);
    uint64_t busy = (uint64_t)(delay > overlap ? delay - overlap : 0) * vi->clock * 65536 / 62500000;
    int actual = (reg & 0x20000) ? (int)(busy / period) : 0;
    return (actual < 65536 ? actual : 65536) - (int)(busy / normal);
}

static osal_inline uint32_t vi_reg(uint32_t address)
{
    return (address & 0x3f) >> 2;
}

enum { VI_LINE_IRQ_SYNC_TICKS = 4 };

static osal_inline uint32_t vi_halfline_count_offset(unsigned halfline, unsigned total,
                                                     uint32_t field_ticks)
{
    return ((uint64_t)halfline * field_ticks + total - 1) / total;
}


unsigned int vi_clock_from_tv_standard(core_system_type tv_standard);
unsigned int vi_expected_refresh_rate_from_tv_standard(core_system_type tv_standard);
double vi_actual_refresh_rate(const struct vi_controller* vi);
unsigned int vi_legacy_savestate_delay(const struct vi_controller* vi);
unsigned int vi_legacy_savestate_count_per_scanline(const struct vi_controller* vi);
void vi_rebase_timing(struct vi_controller* vi, unsigned int legacy_delay);
void vi_restore_line_interrupt(struct vi_controller* vi);
void vi_schedule_vertical_interrupt(struct vi_controller* vi);
void set_vi_vertical_interrupt(struct vi_controller* vi);

void init_vi(struct vi_controller* vi, unsigned int clock, unsigned int expected_refresh_rate,
             struct mi_controller* mi, struct rdp_core* dp);

void poweron_vi(struct vi_controller* vi);

void read_vi_regs(void* opaque, uint32_t address, uint32_t* value);
void write_vi_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void vi_vertical_interrupt_event(void* opaque);
void vi_line_interrupt_event(void* opaque);



#endif

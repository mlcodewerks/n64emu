#include "support.h"
#include "device/device.h"
#include "device/r4300/interrupt.h"
#include "device/rcp/rsp/p_rsp/dpc_bridge.h"
static unsigned presentations;
static struct rdp_core* submitting_dp;
static unsigned rsp_cycles, queued_events, queued_delay, next_vi, next_vi_line, pending_dp_count;
static unsigned command_dma_count;
static int renderer_signals = 1;
void cp0_update_count(struct r4300_core* r){(void)r;}
uint32_t* r4300_cp0_regs(struct cp0* c){return c->regs;}
unsigned int parallelRSPExecutedCycles(void){return rsp_cycles;}
unsigned* get_event(const struct interrupt_queue* q,int type)
{
    (void)q;
    if (!submitting_dp) return NULL;
    if (type == VI_INT && next_vi) return &next_vi;
    if (type == VI_LINE_EVT && next_vi_line) return &next_vi_line;
    if (type == DP_INT && pending_dp_count) return &pending_dp_count;
    if (type == DP_DMA_EVT && command_dma_count) return &command_dma_count;
    return NULL;
}
void add_interrupt_event_count(struct cp0* c, int type, unsigned count)
{
    assert(submitting_dp && c == &submitting_dp->mi->r4300->cp0 && type == DP_DMA_EVT);
    command_dma_count = count;
}
void remove_interrupt_event(struct cp0* cp0)
{
    assert(cp0->q.first && cp0->q.first->data.type == DP_DMA_EVT);
    cp0->q.first = cp0->q.first->next;
    command_dma_count = 0;
}
void remove_event(struct interrupt_queue* q, int type)
{
    (void)q;
    assert(type == DP_DMA_EVT);
    command_dma_count = 0;
}
void add_interrupt_event(struct cp0* c,int type,unsigned delay)
{
    assert(submitting_dp && c == &submitting_dp->mi->r4300->cp0 && type == DP_INT);
    ++queued_events;
    queued_delay = delay;
}
void signal_rcp_interrupt(struct mi_controller* mi,uint32_t irq){assert(irq==MI_INTR_DP);mi->regs[MI_INTR_REG]|=irq;}
void renderer_process_commands(void)
{
    assert(submitting_dp);
    submitting_dp->dpc_regs[DPC_CURRENT_REG] = submitting_dp->dpc_regs[DPC_END_REG];
    if (renderer_signals)
        submitting_dp->mi->regs[MI_INTR_REG] |= MI_INTR_DP;
}
void renderer_present(void){++presentations;}
void init_fb(struct fb* f,struct memory* m,struct rdram* r,struct r4300_core* c){memset(f,0,sizeof(*f));f->mem=m;f->rdram=r;f->r4300=c;}
void poweron_fb(struct fb* f){(void)f;}
void protect_framebuffers(struct fb* f){assert(submitting_dp && f == &submitting_dp->fb);}
void unprotect_framebuffers(struct fb* f){assert(submitting_dp && f == &submitting_dp->fb);}

static void check_counter_backlog(void)
{
    struct rdp_counters c = {0};
    /* Queue future work first, then overlapping command and pipe intervals
     * that start together but retire in a different order. */
    rdp_counters_work(&c, 30, 42, 4);
    rdp_counters_work(&c, 12, 24, 3);
    rdp_counters_work(&c, 3, 18, 1);
    rdp_counters_work(&c, 3, 9, 2);
    rdp_counters_clear(&c, 21, 2);
    rdp_counters_advance(&c, 12);
    assert(c.work_count == 3 && c.work[0].begin == 12 && c.work[0].end == 18);
    assert(c.work[1].begin == 12 && c.work[2].begin == 30);
    assert(rdp_counter_value(&c, 0, 12) == 3);
    assert(rdp_counter_value(&c, 1, 12) == 2);
    rdp_counters_advance(&c, 15);
    assert(c.work_count == 3 && c.work[0].begin == 15 && c.work[1].begin == 15);
    assert(rdp_counter_value(&c, 0, 24) == 7); /* Count overlap only once. */
    assert(rdp_counter_value(&c, 1, 24) == 1);
    rdp_counters_advance(&c, 30);
    assert(c.work_count == 1 && c.work[0].begin == 30 && !c.clear_count);
    assert(rdp_counter_value(&c, 2, 30) == 0);
    rdp_counters_advance(&c, 42);
    assert(!c.work_count && rdp_counter_value(&c, 2, 42) == 4);
    rdp_counters_reset(&c);
}

static void check_sync_full_delay(void)
{
    uint32_t vi[VI_REGS_COUNT] = {
        [VI_STATUS_REG] = 2,
        [VI_WIDTH_REG] = 320,
        [VI_H_START_REG] = (108u << 16) | 748u,
        [VI_V_START_REG] = (34u << 16) | 514u,
        [VI_X_SCALE_REG] = 512,
        [VI_Y_SCALE_REG] = 1024
    };
    struct rdp_core dp = {0};
    assert(rdp_sync_full_delay(&dp) == 1);
    dp.vi_regs = vi;
    assert(rdp_sync_full_delay(&dp) == 320 * 240 * 2);

    /* The fallback pitch is in source pixels and ignores reserved bits. */
    vi[VI_WIDTH_REG] = 0xa0000140u;
    vi[VI_H_START_REG] = 0;
    assert(rdp_sync_full_delay(&dp) == 320 * 240 * 2);

    vi[VI_STATUS_REG] |= 0x40;
    vi[VI_WIDTH_REG] = 640;
    vi[VI_H_START_REG] = (108u << 16) | 748u;
    dp.instruction_timing = 1;
    dp.timing.fb_width = 320;
    assert(rdp_sync_full_delay(&dp) == 320 * 480 * 2);

    vi[VI_V_START_REG] = (514u << 16) | 34u;
    assert(rdp_sync_full_delay(&dp) == 1);
}

static void check_fullsync_scheduling(void)
{
    enum { NO_MODE_CHANGE = -1 };
    static const struct {
        unsigned from_rsp, cache_timing, decoded, backlog, retrace;
        unsigned cycle_type, render_mode;
        int later_image_read;
        unsigned delay;
    } cases[] = {
        {0, 0, 1, 1000,   0, 0, 0, NO_MODE_CHANGE, 935},
        {0, 1, 1, 1000,   0, 0, 0, NO_MODE_CHANGE, 935},
        {1, 0, 1, 1000,   0, 0, 0, NO_MODE_CHANGE, 935},
        {1, 1, 1, 1000,   0, 0, 0, NO_MODE_CHANGE, 935},
        {0, 0, 0,    0,   0, 0, 0, NO_MODE_CHANGE,  80},
        {0, 1, 0,    0,   0, 0, 0, NO_MODE_CHANGE,  80},
        {1, 0, 0,    0,   0, 0, 0, NO_MODE_CHANGE, 160},
        {1, 1, 0,    0,   0, 0, 0, NO_MODE_CHANGE, 160},
        {1, 0, 1,    0,   0, 0, 0, NO_MODE_CHANGE, 115},
        {0, 0, 1, 1000, 920, 0, 0, NO_MODE_CHANGE, 935},
        {1, 0, 1, 1000, 920, 0, 0, NO_MODE_CHANGE, 935},
        {1, 0, 1, 18100,  0, 0, 0x40, NO_MODE_CHANGE, 21596},
        {1, 0, 1, 18100,  0, 0, 0x48, NO_MODE_CHANGE, 22363},
        {1, 0, 1, 1000,   0, 0, 0x48, NO_MODE_CHANGE, 979},
        {1, 0, 1, 1000, 920, 0, 0x48, NO_MODE_CHANGE, 935},
        {1, 1, 1, 1000,   0, 0, 0x48, NO_MODE_CHANGE, 935},
        {1, 0, 1, 18100,  0, 1, 0x48, NO_MODE_CHANGE, 21596},
        {1, 0, 1, 18100,  0, 1, 0, NO_MODE_CHANGE, 21596},
        {1, 0, 1, 18100,  0, 2, 0, NO_MODE_CHANGE, 21596},
        {1, 0, 1, 18100,  0, 3, 0, NO_MODE_CHANGE, 21596},
        /* A later mode command cannot change the first fence's policy. */
        {1, 0, 1, 18100,  0, 0, 0, 1, 18035},
        {1, 0, 1, 18100,  0, 0, 0x40, 0, 21596},
        {1, 0, 1, 18100,  0, 0, 0x48, 0, 22363},
    };
    static struct r4300_core cpu;
    struct vi_controller vi = {0};
    struct mi_controller mi = {0};
    struct rsp_core sp = {0};
    struct rdp_core dp = {0};
    uint32_t commands[6] = {0};
    uint32_t vi_regs[VI_REGS_COUNT] = {
        [VI_STATUS_REG] = 2,
        [VI_V_INTR_REG] = 0x3ff,
        [VI_WIDTH_REG] = 10,
        [VI_V_START_REG] = 8,
        [VI_Y_SCALE_REG] = 1024,
    };
    cpu.vi = &vi;
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 100;
    vi.field_ticks = 10000;
    mi.r4300 = &cpu;
    sp.mem = commands;
    sp.slice_start_clock = 120;
    rsp_cycles = 80;
    init_rdp(&dp, &sp, &mi, NULL, NULL, &cpu);
    dp.vi_regs = vi_regs;
    submitting_dp = &dp;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        poweron_rdp(&dp);
        cpu.cache_timing = cases[i].cache_timing;
        mi.regs[MI_INTR_REG] = 0;
        commands[0] = UINT32_C(0x2f000000) | (cases[i].cycle_type << 20);
        commands[1] = cases[i].render_mode;
        commands[2] = cases[i].decoded ? UINT32_C(0x29000000) : 0;
        unsigned bytes = 4 * sizeof(commands[0]);
        if (cases[i].later_image_read != NO_MODE_CHANGE) {
            commands[4] = UINT32_C(0x2f000000);
            commands[5] = cases[i].later_image_read ? 0x40u : 0;
            bytes = sizeof(commands);
        }
        dp.timing.deadline = cases[i].backlog;
        dp.dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_XBUS_DMEM_DMA;
        next_vi = cases[i].retrace ? 100 + cases[i].retrace : 0;
        queued_events = 0;
        if (cases[i].from_rsp)
            write_rsp_dpc_regs(&dp, DPC_END_REG * 4, bytes, UINT32_MAX);
        else
            write_dpc_regs(&dp, DPC_END_REG * 4, bytes, UINT32_MAX);
        assert(queued_events == 1 && queued_delay == cases[i].delay);
        assert(!(mi.regs[MI_INTR_REG] & MI_INTR_DP));
    }

    /* A close long Off-mode fence can leave one halfline to service DP.
     * If the strobe crosses retrace, it must get no extra allowance. */
    static const struct { unsigned backlog, retrace, line, queued_line, delay; } margin_cases[] = {
        {19060, 9000, 0x3ff,    0, 18995},
        {19090, 9000, 0x3ff,    0, 19025},
        {18098, 9000, 0x3ff,    0, 18980},
        {15758, 5700, 0x3ff,    0, 15693},
        { 1000,  940, 0x3ff,    0,   935},
        /* A comparator before scanout can still set the tighter limit. */
        {18098, 9000,     5, 8950, 18949},
        /* A later comparator cannot move the fence past scanout. */
        {18098, 9000,     5,    0, 18980},
        {18098, 9950,     5,    0, 19930},
        /* The cap also applies after two field periods and preserves the
         * decoded deadline when it falls inside the service margin. */
        {22300, 2850,     5,    0, 22830},
        {22910, 2850,     5,    0, 22845},
    };
    vi_regs[VI_V_SYNC_REG] = 524;
    vi_regs[VI_V_START_REG] = (34u << 16) | 514u;
    commands[0] = UINT32_C(0x2f000000);
    commands[1] = 0x40;
    commands[2] = UINT32_C(0x29000000);
    cpu.cache_timing = 0;
    for (unsigned i = 0; i < sizeof(margin_cases) / sizeof(margin_cases[0]); ++i) {
        poweron_rdp(&dp);
        dp.timing.deadline = margin_cases[i].backlog;
        dp.dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_XBUS_DMEM_DMA;
        next_vi = 100 + margin_cases[i].retrace;
        next_vi_line = margin_cases[i].queued_line ? 100 + margin_cases[i].queued_line : 0;
        vi_regs[VI_V_INTR_REG] = margin_cases[i].line;
        mi.regs[MI_INTR_REG] = 0;
        queued_events = 0;
        write_rsp_dpc_regs(&dp, DPC_END_REG * 4, 4 * sizeof(commands[0]), UINT32_MAX);
        assert(queued_events == 1 && queued_delay == margin_cases[i].delay);
    }

    /* Alternate-row interlace keeps the allowance. A later SetColorImage
     * can change the next fence's width without changing this one. */
    vi_regs[VI_STATUS_REG] = 0x40;
    vi_regs[VI_WIDTH_REG] = 640;
    next_vi = 0;
    cpu.cache_timing = 0;
    commands[0] = UINT32_C(0x3f10013f); /* 320-pixel color image. */
    commands[1] = 0;
    commands[2] = UINT32_C(0x29000000);
    commands[3] = 0;
    commands[4] = UINT32_C(0x3f10027f); /* 640-pixel color image. */
    commands[5] = 0;
    poweron_rdp(&dp);
    dp.timing.deadline = 18100;
    dp.dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_XBUS_DMEM_DMA;
    queued_events = 0;
    write_rsp_dpc_regs(&dp, DPC_END_REG * 4, sizeof(commands), UINT32_MAX);
    assert(dp.timing.fb_width == 640);
    assert(queued_events == 1 && queued_delay == 21596);

    poweron_rdp(&dp);
    dp.timing.deadline = 18100;
    dp.dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_XBUS_DMEM_DMA;
    commands[0] = commands[4];
    queued_events = 0;
    write_rsp_dpc_regs(&dp, DPC_END_REG * 4, sizeof(commands), UINT32_MAX);
    assert(queued_events == 1 && queued_delay == 18035);
    submitting_dp = NULL;
}

static void check_native_rsp_fences(void)
{
    static struct r4300_core cpu;
    struct mi_controller mi = {0};
    uint32_t commands[] = {0x29000000u, 0, 0x29000000u, 0, 0x29000000u, 0};
    struct rsp_core sp = {0};
    struct rdp_core dp = {0};
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 100;
    mi.r4300 = &cpu;
    sp.mem = commands;
    sp.slice_start_clock = 120;
    rsp_cycles = 80;
    init_rdp(&dp, &sp, &mi, NULL, NULL, &cpu);
    poweron_rdp(&dp);
    submitting_dp = &dp;
    renderer_signals = 0;
    queued_events = 0;
    write_rsp_dpc_regs(&dp, DPC_STATUS_REG * 4, DPC_SET_XBUS_DMEM_DMA | DPC_SET_FREEZE, UINT32_MAX);
    write_rsp_dpc_regs(&dp, DPC_END_REG * 4, 8, UINT32_MAX);
    assert(!queued_events && dp.dpc_regs[DPC_CURRENT_REG] == 0);

    sp.slice_start_clock = 124;
    write_rsp_dpc_regs(&dp, DPC_STATUS_REG * 4, DPC_CLR_FREEZE, UINT32_MAX);
    assert(queued_events == 1 && queued_delay == 118);
    assert(!(mi.regs[MI_INTR_REG] & MI_INTR_DP));

    /* The first completion is latched. A later fence must leave it intact. */
    mi.regs[MI_INTR_REG] |= MI_INTR_DP;
    sp.slice_start_clock = 128;
    write_rsp_dpc_regs(&dp, DPC_END_REG * 4, 16, UINT32_MAX);
    assert(queued_events == 2 && queued_delay == 152);
    assert(mi.regs[MI_INTR_REG] & MI_INTR_DP);
    pending_dp_count = 189;
    write_rsp_dpc_regs(&dp, DPC_END_REG * 4, 24, UINT32_MAX);
    assert(queued_events == 2);
    pending_dp_count = 0;

    poweron_rdp(&dp);
    mi.regs[MI_INTR_REG] = 0;
    sp.slice_start_clock = 120;
    commands[0] = 0x24000000u; /* Texture rectangle, split after two words. */
    commands[2] = 0;
    dp.dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_XBUS_DMEM_DMA;
    write_rsp_dpc_regs(&dp, DPC_END_REG * 4, 8, UINT32_MAX);
    assert(queued_events == 2 && dp.timing.pos == 2);
    write_rsp_dpc_regs(&dp, DPC_END_REG * 4, 24, UINT32_MAX);
    assert(queued_events == 3 && queued_delay == 116 && !dp.timing.pos);
    assert(!(mi.regs[MI_INTR_REG] & MI_INTR_DP));
    renderer_signals = 1;
    submitting_dp = NULL;
}

static void check_command_dma(void)
{
    static struct r4300_core cpu;
    uint32_t commands[1024] = {0};
    struct rdram rdram = {.dram = commands, .dram_size = sizeof(commands)};
    struct mi_controller mi = {.r4300 = &cpu};
    struct rsp_core sp = {.mem = commands};
    struct rdp_core dp = {0};
    uint32_t value;

    init_rdp(&dp, &sp, &mi, NULL, &rdram, &cpu);
    poweron_rdp(&dp);
    submitting_dp = &dp;
    renderer_signals = 0;
    write_dpc_regs(&dp, DPC_START_REG * 4, 0x100, UINT32_MAX);
    write_dpc_regs(&dp, DPC_END_REG * 4, 0x120, UINT32_MAX);
    assert(command_dma_count == 3);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 1;
    read_dpc_regs(&dp, DPC_CURRENT_REG * 4, &value);
    assert(value == 0x108);
    write_dpc_regs(&dp, DPC_START_REG * 4, 0x200, UINT32_MAX);
    write_dpc_regs(&dp, DPC_END_REG * 4, 0x208, UINT32_MAX);
    read_dpc_regs(&dp, DPC_STATUS_REG * 4, &value);
    assert((value & 0x700) == 0x700);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 3;
    read_dpc_regs(&dp, DPC_CURRENT_REG * 4, &value);
    assert(value == 0x200 && command_dma_count == 4);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 4;
    read_dpc_regs(&dp, DPC_CURRENT_REG * 4, &value);
    assert(value == 0x208 && !command_dma_count);

    dp.timing.deadline = 1000;
    write_dpc_regs(&dp, DPC_START_REG * 4, 0x300, UINT32_MAX);
    write_dpc_regs(&dp, DPC_END_REG * 4, 0x500, UINT32_MAX);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 30;
    read_dpc_regs(&dp, DPC_STATUS_REG * 4, &value);
    assert((value & (DPC_STATUS_DMA_BUSY | DPC_STATUS_CBUF_READY)) ==
        (DPC_STATUS_DMA_BUSY | DPC_STATUS_CBUF_READY));
    assert(dp.dpc_regs[DPC_CURRENT_REG] == 0x410 && command_dma_count == 34);
    assert(dp.timing.deadline >= 1000);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 1100;
    read_dpc_regs(&dp, DPC_CURRENT_REG * 4, &value);
    assert(value == 0x500 && !command_dma_count);

    /* A partial packet keeps the shuffler busy while it waits for payload. */
    commands[0x500 / 4] = 0x24000000;
    write_dpc_regs(&dp, DPC_END_REG * 4, 0x508, UINT32_MAX);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 1101;
    read_dpc_regs(&dp, DPC_STATUS_REG * 4, &value);
    assert((value & (DPC_STATUS_CMD_BUSY | DPC_STATUS_DMA_BUSY)) == DPC_STATUS_CMD_BUSY);
    write_dpc_regs(&dp, DPC_END_REG * 4, 0x510, UINT32_MAX);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 1102;
    read_dpc_regs(&dp, DPC_STATUS_REG * 4, &value);
    assert(!(value & DPC_STATUS_CMD_BUSY));

    int64_t load_start = cpu.cp0.count_clock * 4;
    rdp_counters_work(&dp.counters, load_start, load_start + 12, 4);
    read_dpc_regs(&dp, DPC_STATUS_REG * 4, &value);
    assert(value & DPC_STATUS_TMEM_BUSY);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 1105;
    read_dpc_regs(&dp, DPC_STATUS_REG * 4, &value);
    assert(!(value & DPC_STATUS_TMEM_BUSY));

    /* Frozen dispatch still fills the FIFO. One word comes from the last
     * address on the bus and subsequent words come from low RDRAM. */
    poweron_rdp(&dp);
    cpu.cache_timing = 1;
    commands[0] = 0x37000000; /* SetFillColor */
    commands[1] = 0x11223344;
    write_dpc_regs(&dp, DPC_STATUS_REG * 4, DPC_SET_FREEZE, UINT32_MAX);
    write_dpc_regs(&dp, DPC_START_REG * 4, 0xfffff8, UINT32_MAX);
    write_dpc_regs(&dp, DPC_END_REG * 4, 0x180, UINT32_MAX);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 1200;
    read_dpc_regs(&dp, DPC_CURRENT_REG * 4, &value);
    assert(value > 0 && value < 0x180 && value == (dp.command_held - 1) * 8);
    assert(dp.command_held > 22 && dp.command_held <= 32 && !dp.timing.fill_color);
    commands[1] = 0x55555555; /* A backing edit cannot replace a fetched command. */
    write_dpc_regs(&dp, DPC_START_REG * 4, 0x200, UINT32_MAX);
    write_dpc_regs(&dp, DPC_END_REG * 4, 0x208, UINT32_MAX);
    read_dpc_regs(&dp, DPC_STATUS_REG * 4, &value);
    assert((value & 0x700) == 0x700);
    write_dpc_regs(&dp, DPC_STATUS_REG * 4, DPC_CLR_FREEZE, UINT32_MAX);
    assert(!dp.command_held && dp.timing.fill_color == 0x11223344);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 1600;
    read_dpc_regs(&dp, DPC_CURRENT_REG * 4, &value);
    assert(value == 0x208 && !command_dma_count);
    assert(!dp.command_source && !dp.command_count);

    /* A new RDRAM command fetch waits for the active SP read grant.
     * A subsequent XBUS command can fetch while that bus is occupied. */
    poweron_rdp(&dp);
    sp.regs[SP_STATUS_REG] = SP_STATUS_DMA_BUSY;
    sp.dma_cycles = 128;
    sp.dma_end_clock = 1660;
    write_dpc_regs(&dp, DPC_START_REG * 4, 0x200, UINT32_MAX);
    write_dpc_regs(&dp, DPC_END_REG * 4, 0x208, UINT32_MAX);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 1659;
    read_dpc_regs(&dp, DPC_CURRENT_REG * 4, &value);
    assert(value == 0x200 && command_dma_count == 1660);
    command_dma_count = 0; /* Pop the event that releases the SP grant. */
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 1661;
    read_dpc_regs(&dp, DPC_CURRENT_REG * 4, &value);
    assert(value == 0x200 && command_dma_count > 1661);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 1675;
    read_dpc_regs(&dp, DPC_CURRENT_REG * 4, &value);
    assert(value == 0x208 && !command_dma_count);
    sp.dma_end_clock = 1800;
    write_dpc_regs(&dp, DPC_STATUS_REG * 4, DPC_SET_XBUS_DMEM_DMA, UINT32_MAX);
    write_dpc_regs(&dp, DPC_START_REG * 4, 0x300, UINT32_MAX);
    write_dpc_regs(&dp, DPC_END_REG * 4, 0x308, UINT32_MAX);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 1676;
    read_dpc_regs(&dp, DPC_CURRENT_REG * 4, &value);
    assert(value == 0x308 && !command_dma_count);
    /* A successor behind a full shuffler and a terminal fence can
     * advance CURRENT before it has permission to execute. */
    poweron_rdp(&dp);
    dp.pipe_sync_deadline = dp.timing.deadline = 3000;
    dp.command_count = dp.command_decoded = 24;
    for (unsigned i = 0; i < 24; ++i) dp.command_release[i] = 2990 * 4;
    commands[0] = 0x37000000;
    commands[1] = 0x13572468;
    write_dpc_regs(&dp, DPC_START_REG * 4, 0, UINT32_MAX);
    write_dpc_regs(&dp, DPC_END_REG * 4, 8, UINT32_MAX);
    assert(dp.command_stopped && !dp.command_held);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 2500;
    read_dpc_regs(&dp, DPC_CURRENT_REG * 4, &value);
    assert(value == 8 && dp.command_held == 1 && !dp.timing.fill_color);
    commands[1] = 0;
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 3100;
    write_dpc_regs(&dp, DPC_END_REG * 4, 16, UINT32_MAX);
    assert(!dp.command_held && !dp.command_stopped && dp.timing.fill_color == 0x13572468);
    /* Before a compact triangle completes, the CPU can still sample
     * the old contents of its trailing scanlines. */
    poweron_rdp(&dp);
    sp.regs[SP_STATUS_REG] = SP_STATUS_HALT;
    dp.timing.fb_address = 0x800;
    dp.timing.fb_size = 2;
    dp.timing.fb_width = 16;
    dp.timing.right = 64;
    dp.timing.bottom = 64;
    const uint32_t tri[] = {0x08800010, 0x00100000, 8u << 16, 0, 0, 0, 8u << 16, 0};
    memcpy(commands, tri, sizeof(tri));
    commands[0x860 / 4] = 0x22232223;
    write_dpc_regs(&dp, DPC_START_REG * 4, 0, UINT32_MAX);
    write_dpc_regs(&dp, DPC_END_REG * 4, sizeof(tri), UINT32_MAX);
    cpu.cp0.count_clock = cpu.cp0.regs[CP0_COUNT_REG] = 3120;
    read_dpc_regs(&dp, DPC_CURRENT_REG * 4, &value);
    assert(value == sizeof(tri) && dp.fb.pending.bytes == 128);
    assert(dp.fb.pending.stride == 32 && dp.fb.pending.end > dp.fb.pending.begin);
    commands[0x860 / 4] = 0;
    assert(dp.fb.pending.words[0x60 / 4] == 0x22232223);
    cpu.cache_timing = 0;
    poweron_rdp(&dp);
    renderer_signals = 1;
    submitting_dp = NULL;
}

static void check_dps(struct rdp_core* dp)
{
    struct cp0* cpu = &dp->mi->r4300->cp0;
    uint32_t value;
    /* CHECK triggers on both edges, GO only on a rising edge. */
    write_dps_regs(dp, DPS_TBIST_REG * 4, 4, UINT32_MAX);
    write_dps_regs(dp, DPS_TBIST_REG * 4, 1, UINT32_MAX);
    cpu->count_clock += 12287;
    read_dps_regs(dp, DPS_TBIST_REG * 4, &value);
    assert(value == 1);
    ++cpu->count_clock;
    read_dps_regs(dp, DPS_TBIST_REG * 4, &value);
    assert(value == 0x7fd);
    write_dps_regs(dp, DPS_TBIST_REG * 4, 4, UINT32_MAX);
    cpu->count_clock += 12288;
    read_dps_regs(dp, DPS_TBIST_REG * 4, &value);
    assert(value == 0x7fc);
    write_dps_regs(dp, DPS_TBIST_REG * 4, 4, UINT32_MAX);
    read_dps_regs(dp, DPS_TBIST_REG * 4, &value);
    assert(!value);
    write_dps_regs(dp, DPS_TBIST_REG * 4, 2, UINT32_MAX);
    cpu->count_clock += 92160;
    read_dps_regs(dp, DPS_TBIST_REG * 4, &value);
    assert(value == 6);
    write_dps_regs(dp, DPS_TBIST_REG * 4, 4, 4);
    cpu->count_clock += 92160;
    read_dps_regs(dp, DPS_TBIST_REG * 4, &value);
    assert(value == 2);

    write_dps_regs(dp, DPS_TEST_MODE_REG * 4, UINT32_MAX, UINT32_MAX);
    read_dps_regs(dp, DPS_TEST_MODE_REG * 4, &value);
    assert(value == 3);
    for (unsigned row = 0; row < 32; ++row) {
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned addr = row * 4 + i;
            write_dps_regs(dp, DPS_BUFTEST_ADDR_REG * 4, 0xffffff80 | addr, UINT32_MAX);
            read_dps_regs(dp, DPS_BUFTEST_ADDR_REG * 4, &value);
            assert(value == addr);
            write_dps_regs(dp, DPS_BUFTEST_DATA_REG * 4, 0x12340000 | addr, UINT32_MAX);
            if (i == 0) write_dps_regs(dp, DPS_BUFTEST_DATA_REG * 4, 0xab000000, 0xff000000);
            read_dps_regs(dp, DPS_BUFTEST_DATA_REG * 4, &value);
            assert(!value); /* Staging alone does not change the row. */
        }
    }
    write_dps_regs(dp, DPS_TEST_MODE_REG * 4, 0, 1);
    write_dps_regs(dp, DPS_BUFTEST_ADDR_REG * 4, 3, UINT32_MAX);
    write_dps_regs(dp, DPS_BUFTEST_DATA_REG * 4, 0, UINT32_MAX);
    write_dps_regs(dp, DPS_TEST_MODE_REG * 4, 1, UINT32_MAX);
    for (unsigned addr = 0; addr < 128; ++addr) {
        write_dps_regs(dp, DPS_BUFTEST_ADDR_REG * 4, addr, UINT32_MAX);
        read_dps_regs(dp, DPS_BUFTEST_DATA_REG * 4, &value);
        const unsigned expected[] = {0xab340000 | addr, 0x12340000 | addr, addr, 0};
        assert(value == expected[addr & 3]);
    }
}

static void check_raster_timing(void)
{
    struct rdp_timing t = {.timed_dma = 1, .cycle_type = 3, .length = 2,
        .words = {0x29000000, 0}};
    unsigned drain = 1 + RDP_TIMING_FULLSYNC_STROBE_CLOCKS + RDP_TIMING_FULLSYNC_RELEASE_CLOCKS;
    assert(rdp_timing_clocks(&t) == 1 + RDP_TIMING_SYNC_DECODE_CLOCKS + RDP_TIMING_FULLSYNC_RELEASE_CLOCKS);
    t.sync_overlap = 20;
    assert(rdp_timing_clocks(&t) == drain);
    t.sync_overlap = 0;
    t.right = t.bottom = 256;
    assert(rdp_timing_clocks(&t) == drain);

    /* The Z coefficients follow the shade payload, and can straddle
     * any DPC_END boundary. A nonzero derivative invalidates the proof. */
    uint32_t packet[28] = {0x0d000000, [24] = 1024u << 13};
    for (unsigned split = 0; split <= 28; ++split) {
        struct rdp_timing z = {.rdram_bytes = 0x800000, .fb_width = 64, .right = 256,
            .modes = 0x30, .z_address = 0x10000};
        rdp_timing_record_uniform(&z, z.z_address, 64, 64, 512);
        rdp_timing_words(&z, packet, split, 0);
        rdp_timing_words(&z, packet + split, 28 - split, 0);
        assert(!z.pos && rdp_timing_triangle_hidden(&z, 0xd, 64));
        assert(!rdp_timing_triangle_hidden(&z, 0xd, 65));
        for (unsigned i = 0; i < 28; ++i)
            rdp_timing_word(&z, i == 26 ? 1 : packet[i], 0);
        assert(!rdp_timing_triangle_hidden(&z, 0xd, 64));
    }
}

int main(void)
{
    unit_headless();static struct r4300_core cpu;static struct rsp_core sp;
    check_counter_backlog();
    check_sync_full_delay();
    check_fullsync_scheduling();
    check_native_rsp_fences();
    check_command_dma();
    check_raster_timing();
    struct mi_controller mi={0};mi.r4300=&cpu;struct rdp_core dp={0};uint32_t value;
    init_rdp(&dp,&sp,&mi,NULL,NULL,&cpu);poweron_rdp(&dp);
    read_dpc_regs(&dp,DPC_STATUS_REG*4,&value);assert(value==DPC_STATUS_START_GCLK);
    dp.dpc_regs[DPC_STATUS_REG] = 0x28;
    dp.pipe_sync_deadline = 102;
    dp.pipe_sync_overhang = 1;
    sp.slice_start_clock = 100;
    sp.slice_overhang = 2;
    rsp_cycles = 2;
    read_rsp_dpc_regs(&dp, DPC_STATUS_REG * 4, &value);
    assert(value == 0x28);
    rsp_cycles = 3;
    read_rsp_dpc_regs(&dp, DPC_STATUS_REG * 4, &value);
    assert(value == 0 && dp.pipe_sync_deadline == 0 && dp.pipe_sync_overhang == 0);
    for(unsigned bit=0;bit<3;++bit){
        write_dpc_regs(&dp,DPC_STATUS_REG*4,3u<<(2*bit),UINT32_MAX);
        assert(!(dp.dpc_regs[DPC_STATUS_REG]&(1u<<bit)));
        write_dpc_regs(&dp,DPC_STATUS_REG*4,2u<<(2*bit),UINT32_MAX);
        write_dpc_regs(&dp,DPC_STATUS_REG*4,3u<<(2*bit),UINT32_MAX);
        assert(dp.dpc_regs[DPC_STATUS_REG]&(1u<<bit));
        write_dpc_regs(&dp,DPC_STATUS_REG*4,1u<<(2*bit),UINT32_MAX);
        assert(!(dp.dpc_regs[DPC_STATUS_REG]&(1u<<bit)));
    }
    write_dpc_regs(&dp,DPC_STATUS_REG*4,DPC_SET_FREEZE,UINT32_MAX);
    write_dpc_regs(&dp,DPC_START_REG*4,0xab001007,UINT32_MAX);
    write_dpc_regs(&dp,DPC_START_REG*4,0x2000,UINT32_MAX); /* First start is latched. */
    assert(dp.dpc_regs[DPC_START_REG]==0x1000);
    write_dpc_regs(&dp,DPC_END_REG*4,0x1007,UINT32_MAX);
    assert(dp.dpc_regs[DPC_CURRENT_REG]==0x1000 && dp.dpc_regs[DPC_END_REG]==0x1000);
    assert(!(dp.dpc_regs[DPC_STATUS_REG]&DPC_STATUS_START_VALID));
    write_dpc_regs(&dp,DPC_CURRENT_REG*4,0x2000,UINT32_MAX);assert(dp.dpc_regs[DPC_CURRENT_REG]==0x1000);
    dp.do_on_unfreeze=DELAY_DP_INT|DELAY_UPDATESCREEN;
    write_dpc_regs(&dp,DPC_STATUS_REG*4,DPC_CLR_FREEZE,UINT32_MAX);
    assert(presentations==1 && !dp.do_on_unfreeze && (mi.regs[MI_INTR_REG]&MI_INTR_DP));
    cpu.cp0.regs[CP0_COUNT_REG]=UINT32_MAX-2;
    write_dpc_regs(&dp,DPC_STATUS_REG*4,DPC_CLR_CLOCK_CTR,UINT32_MAX);
    cpu.cp0.regs[CP0_COUNT_REG]=3;read_dpc_regs(&dp,DPC_CLOCK_REG*4,&value);assert(value==8);
    dp.dpc_regs[DPC_CLOCK_REG]=0xabc;rdp_restore_dpc_clock(&dp,3);assert(rdp_dpc_clock_value(&dp,6)==0xac0);
    check_dps(&dp);
    dp.dpc_regs[DPC_BUFBUSY_REG]=dp.dpc_regs[DPC_PIPEBUSY_REG]=dp.dpc_regs[DPC_TMEM_REG]=99;
    write_dpc_regs(&dp,DPC_STATUS_REG*4,DPC_CLR_CMD_CTR|DPC_CLR_PIPE_CTR|DPC_CLR_TMEM_CTR,UINT32_MAX);
    assert(!dp.dpc_regs[DPC_BUFBUSY_REG] && !dp.dpc_regs[DPC_PIPEBUSY_REG] && !dp.dpc_regs[DPC_TMEM_REG]);
    poweron_rdp(&dp);
    puts("RDP: DPC flags/latches, unfreeze notifications, clock wrap/restore, CPU/RSP SyncFull scheduling, DPS masks passed.");return 0;
}

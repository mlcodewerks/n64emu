

#include "rdp_core.h"
#include "device/rcp/rcp.h"

#include <string.h>

#include "device/memory.h"
#include "device/rdram.h"
#include "device/r4300/cp0.h"
#include "device/r4300/r4300_core.h"
#include "device/rcp/rcp.h"
#include "device/rcp/rsp/rsp_core.h"
#include "device/rcp/rsp/rsp_timing.h"
#if defined(HAVE_PARALLEL_RSP)
#include "device/rcp/rsp/p_rsp/dpc_bridge.h"
#endif
#include "core/backend.h"
#ifdef __LIBRETRO__
#include "renderer_options.h"
#include "softrdp/softrdp_video.h"
#endif

static void observe_busy(void *context, int64_t begin, int64_t end, unsigned mask)
{
    struct rdp_core *dp = context;
    struct rdp_timing *t = &dp->timing;
    struct fb *fb = &dp->fb;
    rdp_counters_work(&dp->counters, begin, end, mask);
    unsigned op = (t->words[0] >> 24) & 63;
    if (!(mask & 2) || t->reject || !t->timed_dma) return;
    if (op == 0x36 || op == 0x24 || op == 0x25) fb->pending.bytes = 0;
    if (op < 8 || op > 15) return;
    fb->pending.bytes = 0;
    if (fb->native_notifications || !fb->rdram || !fb->rdram->dram ||
        t->fb_size < 2 || !t->fb_width || end <= begin) return;
    int top = rdp_timing_signed(t->words[1], 14) >> 2;
    int bottom = (rdp_timing_signed(t->words[0], 14) + 3) >> 2;
    if (top < 0 || bottom <= top) return;
    uint32_t stride = t->fb_width << (t->fb_size - 1);
    uint32_t address = t->fb_address + top * stride;
    uint32_t bytes = (bottom - top) * stride;
    if (((stride | address) & 3) || bytes > sizeof(fb->pending.words) ||
        (uint64_t)address + bytes > fb->rdram->dram_size) return;
    fb->pending.address = address;
    fb->pending.bytes = bytes;
    fb->pending.stride = stride;
    fb->pending.begin = begin;
    fb->pending.end = end;
    memcpy(fb->pending.words, fb->rdram->dram + address / 4, bytes);
}
static void attach_timing(struct rdp_core *dp)
{
    dp->timing.observe_busy = observe_busy;
    dp->timing.busy_context = dp;
    dp->timing.rdram_bytes = dp->fb.rdram ? dp->fb.rdram->dram_size : 0;
    const struct vi_controller *vi = dp->mi->r4300->vi;
    dp->timing.vi_regs = dp->vi_regs;
    dp->timing.vi_field_start = vi ? vi->field_start_count_clock : 0;
    dp->timing.vi_field_ticks = vi ? vi->field_ticks : 0;
#ifndef N64EMU_USF
    dp->timing.overlap_span_startup = !dp->mi->r4300->cache_timing;
#endif
    if (dp->timing.validate_uniform_ram) {
        /* Restoring clears frontend framebuffer protection. Verify every
         * saved proof against synchronized RDRAM before its first use, so
         * intervening untracked CPU stores cannot leave a stale proof. */
        for (unsigned n = 0; n < 8; ++n) {
            struct rdp_uniform_depth *u = &dp->timing.uniform[n];
            if (!u->valid) continue;
            uint64_t pixels = (uint64_t)u->width * u->height;
            if ((u->address & 7) || (uint64_t)u->address + pixels * 2 > dp->timing.rdram_bytes) {
                u->valid = 0; continue;
            }
            for (uint64_t i = 0; i < pixels; ++i) {
                uint32_t address = u->address + (uint32_t)(i * 2);
                uint16_t packed = (uint16_t)(dp->fb.rdram->dram[address >> 2] >> ((address & 2) ? 0 : 16));
                if ((packed & 3) || rdp_timing_decompress_z(packed) != u->z) { u->valid = 0; break; }
            }
        }
        dp->timing.validate_uniform_ram = 0;
    }
}

uint32_t rdp_dpc_clock_value(const struct rdp_core* dp, uint32_t count)
{
    uint32_t elapsed = count - dp->clock_base;
    uint32_t advance = (uint32_t)(((uint64_t)elapsed * 4u) / 3u);

    return (dp->clock_offset + advance) & UINT32_C(0x00ffffff);
}

void rdp_restore_dpc_clock(struct rdp_core* dp, uint32_t count)
{
    dp->clock_base = count;
    dp->clock_offset = dp->dpc_regs[DPC_CLOCK_REG] & UINT32_C(0x00ffffff);
}

static uint32_t dpc_clock_now(struct rdp_core* dp, int from_rsp)
{
    const uint32_t* cp0_regs;

    cp0_update_count(dp->mi->r4300);
    cp0_regs = r4300_cp0_regs(&dp->mi->r4300->cp0);
    uint32_t clock = rdp_dpc_clock_value(dp, cp0_regs[CP0_COUNT_REG]);
#if defined(HAVE_PARALLEL_RSP)
    /* The synchronous RSP slice has not reached CPU COUNT yet. */
    if (from_rsp) {
        uint32_t start = cp0_regs[CP0_COUNT_REG];
        if (dp->instruction_timing)
            start += (uint32_t)(dp->sp->slice_start_clock - dp->mi->r4300->cp0.count_clock);
        clock = rdp_dpc_clock_value(dp, start) + parallelRSPExecutedCycles();
    }
#else
    (void)from_rsp;
#endif
    return clock & UINT32_C(0x00ffffff);
}

static int64_t busy_now(struct rdp_core *dp, int from_rsp)
{
    cp0_update_count(dp->mi->r4300);
#if defined(HAVE_PARALLEL_RSP)
    if (from_rsp) return dp->sp->slice_start_clock * 4 +
        (int64_t)parallelRSPExecutedCycles() * 3 - dp->sp->slice_overhang;
#else
    (void)from_rsp;
#endif
    return dp->mi->r4300->cp0.count_clock * 4;
}
static void retire_counters(struct rdp_core *dp, int64_t now)
{
    int64_t horizon = dp->mi->r4300->cp0.count_clock * 4;
    if (dp->sp->rsp_task_locked && dp->sp->slice_start_clock * 4 < horizon)
        horizon = dp->sp->slice_start_clock * 4;
    if (now < horizon) horizon = now;
    rdp_counters_advance(&dp->counters, horizon);
}
static void read_busy(struct rdp_core *dp, unsigned reg, int from_rsp)
{
    if (reg == DPC_STATUS_REG && dp->pipe_sync_deadline > 0 &&
        busy_now(dp, from_rsp) >= dp->pipe_sync_deadline * 4 - dp->pipe_sync_overhang) {
        dp->dpc_regs[DPC_STATUS_REG] &= ~UINT32_C(0x28);
        dp->pipe_sync_deadline = 0;
        dp->pipe_sync_overhang = 0;
    }
    if (!dp->instruction_timing || reg < DPC_BUFBUSY_REG || reg > DPC_TMEM_REG) return;
    int64_t now = busy_now(dp, from_rsp);
    dp->dpc_regs[reg] = rdp_counter_value(&dp->counters, reg - DPC_BUFBUSY_REG, now);
    retire_counters(dp, now);
}

uint32_t rdp_sync_full_delay(const struct rdp_core* dp)
{
    /* The fallback estimates a whole frame from programmed VI geometry. */
    /* An idle FullSync has one RDP delivery clock, rounded up to one COUNT
     * tick. Any known queued work is accounted for by the caller. */
    const uint32_t min_delay = 1;
    if (!dp->vi_regs) return min_delay;
    const uint32_t* vi = dp->vi_regs;
    uint32_t hs = (vi[VI_H_START_REG] >> 16) & 1023, he = vi[VI_H_START_REG] & 1023;
    uint32_t vs = (vi[VI_V_START_REG] >> 16) & 1023, ve = vi[VI_V_START_REG] & 1023;
    uint32_t pitch = vi[VI_WIDTH_REG] & 4095;
    uint32_t x_scale = vi[VI_X_SCALE_REG] & 4095, y_scale = vi[VI_Y_SCALE_REG] & 4095;
    if (ve <= vs || !y_scale) return min_delay;
    /* The programmed source pitch is already in pixels. Scale only the
     * output window, whose width is in video clocks and height in halflines. */
    uint32_t w = he > hs && x_scale ? (he - hs) * x_scale / 1024 : pitch;
    uint32_t h = (ve - vs) * y_scale / 2048;
    /* A doubled VI pitch scans alternate rows of an interlaced color image.
     * The geometry above counts one field, but SyncFull completes the whole
     * rendered frame. Y_SCALE-based interlace already counts both fields;
     * distinguish the two layouts using the native color-image pitch. */
    if (dp->instruction_timing && rdp_timing_vi_alternate_rows(vi, dp->timing.fb_width))
        h *= 2;
    uint32_t ticks = w * h * 2;
    return ticks > min_delay ? ticks : min_delay;
}

#ifndef N64EMU_USF
static uint32_t rdp_until_field_edge(uint32_t delay, uint32_t next, uint32_t field_ticks)
{
    return delay < next ? next - delay : field_ticks - (delay - next) % field_ticks;
}

static uint32_t rdp_next_vi_retrace(const struct rdp_core *dp, uint32_t field_ticks)
{
    const struct cp0 *cp0 = &dp->mi->r4300->cp0;
    const uint32_t count = cp0->regs[CP0_COUNT_REG];
    const unsigned *event = get_event(&cp0->q, VI_LINE_EVT);
    if (event) return *event - count;

    event = get_event(&cp0->q, VI_INT);
    if (!event) return UINT32_MAX;
    const uint32_t until_boundary = *event - count;
    const uint32_t *vi = dp->vi_regs;
    if (until_boundary > field_ticks || !vi || !(vi[VI_STATUS_REG] & 3u))
        return until_boundary;

    const unsigned line = vi[VI_V_INTR_REG] & 0x3ffu;
    const unsigned total = (vi[VI_V_SYNC_REG] & 0x3ffu) + 1u;
    if (line >= total) return until_boundary;

    /* The host boundary queues the next comparator edge. Project that phase
     * for fences submitted after this field's edge has already been serviced. */
    uint64_t next = (uint64_t)until_boundary +
        vi_halfline_count_offset(line, total, field_ticks) + VI_LINE_IRQ_SYNC_TICKS;
    if (next > field_ticks) next -= field_ticks;
    return (uint32_t)next;
}

static uint32_t rdp_progressive_scanout_allowance(const struct rdp_core *dp,
    uint32_t field_ticks, uint32_t delay)
{
    const uint32_t *vi = dp->vi_regs;
    if (!vi || (vi[VI_STATUS_REG] & 3u) < 2u || (vi[VI_STATUS_REG] & 0x40u))
        return UINT32_MAX;

    const struct cp0 *cp0 = &dp->mi->r4300->cp0;
    const unsigned *event = get_event(&cp0->q, VI_INT);
    if (!event) return UINT32_MAX;
    const uint32_t next = *event - cp0->regs[CP0_COUNT_REG];
    if (next > field_ticks) return UINT32_MAX;

    /* The VI comparator can fire after the field boundary. An estimated DP
     * extension up to that comparator would miss the earlier scanout.
     * Leave a halfline for DP service and keep the decoded fence as a floor. */
    const uint32_t halflines = (vi[VI_V_SYNC_REG] & 1023u) + 1u;
    const uint32_t margin = ((uint64_t)field_ticks + halflines - 1u) / halflines;
    const uint32_t until_field = rdp_until_field_edge(delay, next, field_ticks);
    return until_field > margin ? until_field - margin : 0;
}

static uint32_t rdp_retrace_service_margin(const uint32_t *vi,
    uint32_t field_ticks, uint32_t until_vi)
{
    if (!vi || (vi[VI_STATUS_REG] & 3u) < 2u) return 1;

    uint32_t halflines = (vi[VI_V_SYNC_REG] & 1023u) + 1u;
    uint32_t first = (vi[VI_V_START_REG] >> 16) & 1023u;
    uint32_t last = vi[VI_V_START_REG] & 1023u;
    if (first >= last || last > halflines) return 1;

    /* When a decoded fence is within one vertical blanking interval of
     * retrace, leave a halfline to service DP before VI. Apply the margin
     * to the estimated allowance, with the decoded deadline as its floor. */
    uint32_t blank = halflines - (last - first);
    if ((uint64_t)until_vi * halflines > (uint64_t)field_ticks * blank)
        return 1;
    return ((uint64_t)field_ticks + halflines - 1u) / halflines;
}
#endif

static void process_dpc_commands_at(struct rdp_core* dp, int from_rsp,
                                    int64_t submitted, unsigned submitted_overhang)
{
    uint32_t dp_pending;
    struct rdp_timing_sync sync = {0};
    if (dp->dpc_regs[DPC_CURRENT_REG] == dp->dpc_regs[DPC_END_REG])
        return;

    attach_timing(dp);
    dp_pending = dp->mi->regs[MI_INTR_REG] & MI_INTR_DP;
    if (dp->instruction_timing && (from_rsp || dp->vi_regs || dp->timing.observe_fetch)) {
        struct rdp_timing_bus bus = {0};
        if (dp->sample_bus) dp->sample_bus(dp->bus_context, &bus);
        dp->timing.bus = bus.active || bus.fill_refresh_load ? &bus : NULL;
        dp->timing.rdram_commands = !(dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_XBUS_DMEM_DMA);
        dp->timing.flush_spans = (dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FLUSH) != 0;
        uint32_t begin = dp->dpc_regs[DPC_CURRENT_REG] & 0xfffff8;
        dp->timing.command_address = begin;
        /* The last fetch before wrap has an exclusive end of 1 << 24. */
        uint32_t end = dp->dpc_regs[DPC_END_REG] & ~7u;
        const uint32_t ram_size = dp->timing.rdram_bytes;
        for (uint32_t at = begin; at < end;) {
            uint32_t count = (end - at) / 4;
            const uint32_t *source;
            if (dp->command_source) {
                source = dp->command_source + (at - begin) / 4;
            } else if (dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_XBUS_DMEM_DMA) {
                uint32_t available = (4096 - (at & 4095)) / 4;
                if (count > available) count = available;
                source = dp->sp->mem + ((at & 4095) >> 2);
            } else if (at < ram_size) {
                uint32_t available = (ram_size - at) / 4;
                if (count > available) count = available;
                source = dp->fb.rdram->dram + (at >> 2);
            } else {
                const uint32_t zero = 0;
                rdp_timing_words_sync_at(&dp->timing, &zero, 1, submitted, submitted_overhang, &sync);
                at += 4;
                continue;
            }
            rdp_timing_words_sync_at(&dp->timing, source, count, submitted, submitted_overhang, &sync);
            at += count * 4;
        }
        dp->timing.bus = NULL;
        dp->timing.flush_spans = 0;
    }
    retire_counters(dp, dp->mi->r4300->cp0.count_clock * 4);
    framebuffer_prepare_gpu(&dp->fb);
    renderer_process_commands();
    protect_framebuffers(&dp->fb);
    dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_CBUF_READY;
    if (sync.seen && dp->timing.timed_dma &&
        (dp->dpc_regs[DPC_END_REG] & 0xffffff) != dp->dma_end)
        dp->command_stopped = 1;
    if (sync.seen && (dp->command_stopped ||
        (!dp->timing.pos && ((dp->timing.words[0] >> 24) & 63) == 0x29))) {
        dp->pipe_sync_deadline = dp->timing.deadline > 0 ? dp->timing.deadline : 1;
        dp->pipe_sync_overhang = dp->timing.deadline > 0 ? dp->timing.clock_overhang : 0;
    }

    /* Native RSP submissions can publish a decoded FullSync even when the
     * renderer has no completion signal. Preserve any latched DP interrupt. */
    const int decoded_rsp_fence = from_rsp && sync.seen;
#ifdef RDP_TIMING_OBSERVE_QUEUE
    if (sync.seen)
        RDP_TIMING_OBSERVE_QUEUE(0, dp->mi->r4300->cp0.count_clock,
            sync.deadline, dp->timing.deadline, dp_pending,
            get_event(&dp->mi->r4300->cp0.q, DP_INT) != NULL);
#endif
    if (decoded_rsp_fence || (!dp_pending && (dp->mi->regs[MI_INTR_REG] & MI_INTR_DP)))
    {
        if (from_rsp || dp->vi_regs)
        {
            /* Retain the LLE completion approximation at SyncFull, rather
             * than consuming any pending DP bit at graphics-task return. */
            if (!dp_pending)
                dp->mi->regs[MI_INTR_REG] &= ~MI_INTR_DP;
            if (!get_event(&dp->mi->r4300->cp0.q, DP_INT))
            {
                cp0_update_count(dp->mi->r4300);
                /* Use the decoded fence when available. It already includes
                 * packet delivery and excludes work after the first FullSync. */
                int64_t deadline = sync.seen ? sync.deadline : dp->timing.deadline;
                int64_t work = dp->instruction_timing ? deadline - dp->mi->r4300->cp0.count_clock : 0;
                uint64_t remaining = work > 0 ? (uint64_t)work : 0;
                if (!sync.seen) {
                    uint64_t fallback = rdp_sync_full_delay(dp);
#if defined(HAVE_PARALLEL_RSP)
                    if (from_rsp) {
                        /* RSP slices are based on scheduled time. The CPU may
                         * service a continuation before or after that clock. */
                        int64_t until_submit = submitted - dp->mi->r4300->cp0.count_clock;
                        if (!dp->instruction_timing)
                            fallback += rsp_count_ticks(parallelRSPExecutedCycles(), 0);
                        else if (until_submit > 0)
                            fallback += (uint64_t)until_submit;
                    }
#endif
                    if (remaining < fallback)
                        remaining = fallback;
                }
                uint32_t delay = remaining > UINT32_MAX ? UINT32_MAX : (uint32_t)remaining;
#ifndef N64EMU_USF
                /* Use the decoded deadline for one-cycle RSP fences with
                 * framebuffer reads disabled. Keep the scanout allowance
                 * for interlace that fetches alternating framebuffer rows. */
                int unadjusted_rsp_fence = decoded_rsp_fence && sync.one_cycle_without_image_read &&
                    !rdp_timing_vi_alternate_rows(dp->vi_regs, sync.fb_width);
                if (dp->instruction_timing && !dp->mi->r4300->cache_timing &&
                    !unadjusted_rsp_fence) {
                    /* Preserve the calibrated allowance for progressive
                     * framebuffer feedback below the ramp. Bound the adjusted
                     * delay by three fields while preserving the raster deadline. */
                    const int progressive_aa_fence = decoded_rsp_fence && sync.one_cycle_aa_image_read &&
                        dp->vi_regs && (dp->vi_regs[VI_STATUS_REG] & 0x42u) == 2u;
                    uint64_t estimated_delay = (uint64_t)delay * 5 / 4;
                    uint32_t field_ticks = dp->timing.vi_field_ticks;
                    if (field_ticks) {
                        uint64_t ramp_start = (uint64_t)field_ticks * 8 / 5;
                        uint64_t excess = delay > ramp_start ? delay - ramp_start : 0;
                        uint64_t ramped_delay = delay + excess * 175 / 100;
                        if (progressive_aa_fence)
                            ramped_delay += delay / 20;
                        uint64_t field_limit = (uint64_t)field_ticks * 3;
                        if (estimated_delay > ramped_delay)
                            estimated_delay = ramped_delay;
                        if (estimated_delay > field_limit)
                            estimated_delay = delay > field_limit ? delay : field_limit;
                        const int long_rsp_fence = decoded_rsp_fence &&
                            (uint64_t)delay * 2 >= (uint64_t)field_ticks * 3;
                        /* For work within two fields, keep the estimated allowance
                         * from moving an on-time raster fence past a retrace. */
                        if (estimated_delay > delay && delay <= (uint64_t)field_ticks * 2) {
                            const uint32_t next_vi = rdp_next_vi_retrace(dp, field_ticks);
                            if (next_vi <= field_ticks) {
                                /* A sync pulse can carry an otherwise on-time
                                 * raster across retrace. Avoid granting a full
                                 * new field of allowance on that transition. */
                                if (sync.seen && delay >= next_vi) {
                                    uint64_t previous_retrace = delay - (delay - next_vi) % field_ticks;
                                    int64_t drain = sync.drain_deadline - dp->mi->r4300->cp0.count_clock;
                                    if (drain <= 0 || (uint64_t)drain < previous_retrace)
                                        estimated_delay = delay;
                                }
                                uint32_t until_vi = rdp_until_field_edge(delay, next_vi, field_ticks);
                                /* Leave time to service longer RSP fences when
                                 * the adjusted deadline nears retrace. */
                                uint32_t margin = long_rsp_fence ?
                                    rdp_retrace_service_margin(dp->vi_regs, field_ticks, until_vi) : 1;
                                uint32_t allowance = until_vi > margin ? until_vi - margin : 0;
                                if (estimated_delay - delay > allowance)
                                    estimated_delay = (uint64_t)delay + allowance;
                            }
                        }
                        if (long_rsp_fence && estimated_delay > delay) {
                            uint32_t allowance = rdp_progressive_scanout_allowance(dp, field_ticks, delay);
                            if (estimated_delay - delay > allowance)
                                estimated_delay = (uint64_t)delay + allowance;
                        }
                    }
                    /* Calibrate the additional allowance for progressive scanout
                     * with one-cycle antialiased framebuffer feedback. */
                    if (progressive_aa_fence)
                        estimated_delay = delay + (estimated_delay - delay) * 97 / 100;
                    delay = estimated_delay > UINT32_MAX ? UINT32_MAX : (uint32_t)estimated_delay;
                }
#endif
                if (!dp_pending || delay)
                    add_interrupt_event(&dp->mi->r4300->cp0, DP_INT, delay);
            }
        }
        else
            signal_rcp_interrupt(dp->mi, MI_INTR_DP);
    }
}

static void process_dpc_commands(struct rdp_core* dp, int from_rsp)
{
    if (dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) return;
    int64_t now = busy_now(dp, from_rsp);
    process_dpc_commands_at(dp, from_rsp, (now + 3) / 4, (unsigned)-now & 3);
}

/* The shuffler requests ten words when its 32-word FIFO has room. */
enum { DPC_BURST_WORDS = 10, DPC_FIFO_WORDS = 32, DPC_REQUEST_LIMIT = 22 };

static void dpc_fifo_decode(void* opaque, int64_t release, unsigned words)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    /* The decoder can run ahead of the emulated clock. Keep a packet in
     * the FIFO until the command unit can accept it, so a full FIFO stops
     * CURRENT while the rasterizer is still working on earlier spans. */
    if (!dp->mi->r4300->cache_timing && release > dp->dma_quarters)
        release = dp->dma_quarters;
    while (words-- && dp->command_decoded < dp->command_count)
        dp->command_release[dp->command_decoded++] = release;
}

static void dpc_fifo_retire(struct rdp_core* dp, int64_t now)
{
    unsigned read = 0;
    /* FREEZE stops the command reader. Already-issued raster work may
     * finish, but the queued command words still occupy FIFO space. */
    if (!(dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE))
        while (read < dp->command_decoded && dp->command_release[read] <= now) ++read;
    if (read) {
        dp->command_count -= read;
        dp->command_decoded -= read;
        memmove(dp->command_release, dp->command_release + read,
                dp->command_count * sizeof(dp->command_release[0]));
    }
    if (dp->command_count <= DPC_REQUEST_LIMIT) dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_CBUF_READY;
    else dp->dpc_regs[DPC_STATUS_REG] &= ~DPC_STATUS_CBUF_READY;
}

static void dpc_latch_start(struct rdp_core* dp)
{
    uint32_t* regs = dp->dpc_regs;
    regs[DPC_CURRENT_REG] = regs[DPC_START_REG];
    dp->dma_end = regs[DPC_END_REG];
    dp->dma_xbus = regs[DPC_STATUS_REG] & DPC_STATUS_XBUS_DMEM_DMA;
    regs[DPC_STATUS_REG] &= ~(DPC_STATUS_END_VALID | DPC_STATUS_START_VALID);
}

static void dpc_dma_schedule(struct rdp_core* dp, int64_t due)
{
    struct cp0* cp0 = &dp->mi->r4300->cp0;
    add_interrupt_event_count(cp0, DP_DMA_EVT, cp0->regs[CP0_COUNT_REG] +
        (uint32_t)((due + 3) / 4 - cp0->count_clock));
}

/* FREEZE inhibits dispatch, but the DMA engine still fills the FIFO.
 * Snapshot the fetched words so later RDRAM/DMEM writes cannot change
 * commands that have already crossed the read cursor. */
static void dpc_hold_commands(struct rdp_core* dp, uint32_t address, uint32_t end)
{
    const struct rdram* ram = dp->fb.rdram;
    for (; address < end; address += 8) {
        uint32_t words[2] = {0};
        if (dp->dma_xbus)
            memcpy(words, dp->sp->mem + ((address & 4095) / 4), sizeof(words));
        else if (address + 8 <= ram->dram_size)
            memcpy(words, ram->dram + address / 4, sizeof(words));
        memcpy(&dp->command_release[dp->command_count++], words, sizeof(words));
        ++dp->command_held;
    }
}

static void dpc_resume_commands(struct rdp_core* dp, int64_t now)
{
    uint32_t* regs = dp->dpc_regs;
    dp->command_stopped = 0;
    if (!dp->command_held) return;
    uint32_t buffer[2 * DPC_FIFO_WORDS];
    unsigned bytes = dp->command_held * 8;
    memcpy(buffer, dp->command_release + dp->command_count - dp->command_held, bytes);
    dp->command_held = 0;
    uint32_t current = regs[DPC_CURRENT_REG], end = regs[DPC_END_REG];
    uint32_t xbus = regs[DPC_STATUS_REG] & DPC_STATUS_XBUS_DMEM_DMA;
    regs[DPC_CURRENT_REG] = (current - bytes) & 0xffffff;
    regs[DPC_END_REG] = regs[DPC_CURRENT_REG] + bytes;
    regs[DPC_STATUS_REG] = (regs[DPC_STATUS_REG] & ~DPC_STATUS_XBUS_DMEM_DMA) | dp->dma_xbus;
    dp->command_source = buffer;
    dp->timing.timed_dma = dp->mi->r4300->cache_timing;
    dp->timing.observe_fetch = dpc_fifo_decode;
    process_dpc_commands_at(dp, dp->dma_from_rsp, (now + 3) / 4, (unsigned)-now & 3);
    dp->timing.observe_fetch = NULL;
    dp->timing.timed_dma = 0;
    dp->command_source = NULL;
    regs[DPC_CURRENT_REG] = current;
    regs[DPC_END_REG] = end;
    regs[DPC_STATUS_REG] = (regs[DPC_STATUS_REG] & ~DPC_STATUS_XBUS_DMEM_DMA) | xbus;
    dp->dma_quarters = now;
}

static void dpc_dma_deliver(struct rdp_core* dp, unsigned beats)
{
    uint32_t* regs = dp->dpc_regs;
    uint32_t end = regs[DPC_CURRENT_REG] + beats * 8;
    dp->dma_beats -= beats;
    int64_t start = dp->dma_quarters;
    dp->dma_quarters += (int64_t)beats * 3;
    /* The 2 KiB burst limit guarantees that no delivery straddles
     * the 24-bit wrap. Keep the exclusive end intact until decoded. */
    if (dp->dma_end >= regs[DPC_CURRENT_REG] && end > dp->dma_end) end = dp->dma_end;
    if (end <= regs[DPC_CURRENT_REG]) return;

    if (dp->command_stopped || (regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE)) {
        dpc_hold_commands(dp, regs[DPC_CURRENT_REG], end);
        regs[DPC_CURRENT_REG] = end & 0x00ffffff;
        return;
    }
    uint32_t guest_end = regs[DPC_END_REG];
    uint32_t guest_xbus = regs[DPC_STATUS_REG] & DPC_STATUS_XBUS_DMEM_DMA;
    regs[DPC_END_REG] = end;
    regs[DPC_STATUS_REG] = (regs[DPC_STATUS_REG] & ~DPC_STATUS_XBUS_DMEM_DMA) | dp->dma_xbus;
    if (dp->instruction_timing) {
        dp->command_count += (end - regs[DPC_CURRENT_REG]) / 8;
        dp->timing.timed_dma = dp->mi->r4300->cache_timing;
        dp->timing.observe_fetch = dpc_fifo_decode;
    }
    process_dpc_commands_at(dp, dp->dma_from_rsp, (start + 3) / 4, (unsigned)-start & 3);
    dp->timing.timed_dma = 0;
    dp->timing.observe_fetch = NULL;
    regs[DPC_CURRENT_REG] = end & 0x00ffffff;
    regs[DPC_END_REG] = guest_end;
    regs[DPC_STATUS_REG] = (regs[DPC_STATUS_REG] & ~DPC_STATUS_XBUS_DMEM_DMA) | guest_xbus;
}

static void dpc_cancel_dma_event(struct cp0 *cp0)
{
    /* MMIO polling can finish a burst before the event handler runs.
     * Rebase the CPU scheduler if this removes its next deadline. */
    if (cp0->q.first && cp0->q.first->data.type == DP_DMA_EVT)
        remove_interrupt_event(cp0);
    else remove_event(&cp0->q, DP_DMA_EVT);
}

static void dpc_dma_advance(struct rdp_core* dp, int64_t now)
{
    uint32_t* regs = dp->dpc_regs;
    struct cp0* cp0 = &dp->mi->r4300->cp0;
    if (!(regs[DPC_STATUS_REG] & DPC_STATUS_DMA_BUSY)) return;
    if ((regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) &&
        (!dp->instruction_timing || !dp->mi->r4300->cache_timing)) return;

    for (;;) {
        if (dp->dma_beats) {
            int64_t due = dp->dma_quarters + (int64_t)dp->dma_beats * 3;
            if (due > now) {
                if (now >= dp->dma_quarters + 3)
                    dpc_dma_deliver(dp, (unsigned)((now - dp->dma_quarters) / 3));
                if (!get_event(&cp0->q, DP_DMA_EVT)) dpc_dma_schedule(dp, due);
                break;
            }
            dpc_cancel_dma_event(cp0);
            dpc_dma_deliver(dp, dp->dma_beats);
        }
        if (regs[DPC_CURRENT_REG] == dp->dma_end && (regs[DPC_STATUS_REG] & DPC_STATUS_END_VALID))
            dpc_latch_start(dp);
        if (regs[DPC_CURRENT_REG] == dp->dma_end) {
            regs[DPC_STATUS_REG] &= ~DPC_STATUS_DMA_BUSY;
            dpc_fifo_retire(dp, now);
            break;
        }
        if (dp->dma_quarters > now) {
            if (!get_event(&cp0->q, DP_DMA_EVT)) dpc_dma_schedule(dp, dp->dma_quarters);
            break;
        }
        dpc_fifo_retire(dp, dp->dma_quarters);
        if (dp->command_count > DPC_REQUEST_LIMIT) {
            unsigned need = dp->command_count - DPC_REQUEST_LIMIT;
            if ((regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) || need > dp->command_decoded) break;
            dp->dma_quarters = dp->command_release[need - 1];
            if (dp->dma_quarters > now) {
                if (!get_event(&cp0->q, DP_DMA_EVT)) dpc_dma_schedule(dp, dp->dma_quarters);
                break;
            }
            dpc_cancel_dma_event(cp0);
            dpc_fifo_retire(dp, dp->dma_quarters);
        }
        uint32_t address = regs[DPC_CURRENT_REG];
        unsigned beats = ((dp->dma_end - address) & 0x00ffffff) / 8;
        unsigned page = (2048 - (address & 2047)) / 8;
        if (beats > page) beats = page;
        dp->dma_beats = beats < DPC_BURST_WORDS ? beats : DPC_BURST_WORDS;
        /* RI grants command reads in bursts. The address and read-return
         * interval precedes the first beat, including on a restarted list.
         * Once issued the burst keeps its deadline across CURRENT reads. */
        if (!dp->dma_xbus && dp->instruction_timing && dp->mi->r4300->cache_timing) {
            /* A continuous native DMA stream competes for each command
             * grant. The opening wait already paid for the SP transfer
             * if this burst starts on its completion edge. */
            struct rsp_core *sp = dp->sp;
            if (sp && !(sp->regs[SP_STATUS_REG] & SP_STATUS_HALT) && sp->dma_end_clock &&
                dp->dma_quarters != sp->dma_end_clock * 4 - sp->dma_end_overhang &&
                sp->dma_end_clock * 4 + 128 >= now && !(sp->fifo[0].memaddr & 0x1000)) {
                unsigned beats_sp = ((sp->fifo[0].length & 0xff8) + 8) / 8;
                if (beats_sp > 64) beats_sp = 64;
                /* Reserve an additional 128-byte parcel for scanout. */
                if (dp->vi_regs && dp->vi_regs[VI_H_START_REG] &&
                    (dp->vi_regs[VI_STATUS_REG] & 3) >= 2) beats_sp += 16;
                dp->dma_quarters += (beats_sp + 16) * 3;
            }
            dp->dma_quarters += 18 * 3;
        }
    }
}

void rdp_dma_event(void* opaque)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    dpc_dma_advance(dp, busy_now(dp, 0));
}

static void dpc_dma_submit(struct rdp_core* dp, int from_rsp, int64_t now)
{
    if (dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_DMA_BUSY) return;
    if (dp->dpc_regs[DPC_CURRENT_REG] == dp->dma_end) return;
    dp->dma_from_rsp = from_rsp;
    dp->dma_quarters = now;
    /* A newly submitted RDRAM list cannot take the RI read grant from
     * an in-flight SP transfer. XBUS reads use DMEM, and work already
     * in the command FIFO can continue executing during the wait. */
    const struct r4300_core* cpu = dp->mi->r4300;
    const struct rsp_core* sp = dp->sp;
    if (!dp->dma_xbus && dp->instruction_timing && cpu->cache_timing && sp &&
        sp->dma_cycles && (sp->regs[SP_STATUS_REG] & SP_STATUS_DMA_BUSY)) {
        int64_t ready = sp->dma_end_clock * 4 - sp->dma_end_overhang;
        if (ready > now) dp->dma_quarters = ready;
    }
    dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_DMA_BUSY;
    dpc_dma_advance(dp, now);
}

static void update_dpc_status(struct rdp_core* dp, uint32_t w, int from_rsp)
{
    const uint32_t xbus = w & (DPC_CLR_XBUS_DMEM_DMA | DPC_SET_XBUS_DMEM_DMA);
    if (xbus == DPC_CLR_XBUS_DMEM_DMA) dp->dpc_regs[DPC_STATUS_REG] &= ~DPC_STATUS_XBUS_DMEM_DMA;
    if (xbus == DPC_SET_XBUS_DMEM_DMA) dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_XBUS_DMEM_DMA;

    const uint32_t flush = w & (DPC_CLR_FLUSH | DPC_SET_FLUSH);
    if (flush == DPC_CLR_FLUSH) dp->dpc_regs[DPC_STATUS_REG] &= ~DPC_STATUS_FLUSH;
    if (flush == DPC_SET_FLUSH) dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_FLUSH;

    /* clear / set freeze */
    if ((w & (DPC_CLR_FREEZE | DPC_SET_FREEZE)) == DPC_CLR_FREEZE)
    {
        uint32_t frozen = dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE;
        dp->dpc_regs[DPC_STATUS_REG] &= ~DPC_STATUS_FREEZE;

        if (dp->do_on_unfreeze & DELAY_DP_INT)
            signal_rcp_interrupt(dp->mi, MI_INTR_DP);
        if (dp->do_on_unfreeze & DELAY_UPDATESCREEN)
            renderer_present();
        dp->do_on_unfreeze = 0;
        if (dp->fb.rdram) {
            int64_t now = busy_now(dp, from_rsp);
            if (frozen) {
                dpc_fifo_retire(dp, now);
                dpc_resume_commands(dp, now);
            }
            if (dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_DMA_BUSY) {
                if (frozen && dp->dma_quarters < now) dp->dma_quarters = now;
                dpc_dma_advance(dp, now);
            }
            else dpc_dma_submit(dp, from_rsp, now);
        } else process_dpc_commands(dp, from_rsp);
    }
    if ((w & (DPC_CLR_FREEZE | DPC_SET_FREEZE)) == DPC_SET_FREEZE) {
        if (dp->instruction_timing && dp->fb.rdram)
            dpc_fifo_retire(dp, busy_now(dp, from_rsp));
        dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_FREEZE;
        /* In-flight reads continue until the command buffer is full. */
    }

    if (dp->instruction_timing && (w & (DPC_CLR_TMEM_CTR | DPC_CLR_PIPE_CTR | DPC_CLR_CMD_CTR))) {
        int64_t now = busy_now(dp, from_rsp);
        unsigned mask = ((w & DPC_CLR_CMD_CTR) ? 1 : 0) |
            ((w & DPC_CLR_PIPE_CTR) ? 2 : 0) | ((w & DPC_CLR_TMEM_CTR) ? 4 : 0);
        rdp_counters_clear(&dp->counters, now, mask);
        retire_counters(dp, now);
    }
    if (w & DPC_CLR_TMEM_CTR) dp->dpc_regs[DPC_TMEM_REG] = 0;
    if (w & DPC_CLR_PIPE_CTR) dp->dpc_regs[DPC_PIPEBUSY_REG] = 0;
    if (w & DPC_CLR_CMD_CTR) dp->dpc_regs[DPC_BUFBUSY_REG] = 0;

    /* clear clock counter */
    if (w & DPC_CLR_CLOCK_CTR)
    {
        const uint32_t* cp0_regs;

        cp0_update_count(dp->mi->r4300);
        cp0_regs = r4300_cp0_regs(&dp->mi->r4300->cp0);
        dp->clock_base = cp0_regs[CP0_COUNT_REG];
        dp->clock_offset = 0;
#if defined(HAVE_PARALLEL_RSP)
        if (from_rsp) {
            if (dp->instruction_timing)
                dp->clock_base += (uint32_t)(dp->sp->slice_start_clock - dp->mi->r4300->cp0.count_clock);
            dp->clock_offset = -parallelRSPExecutedCycles();
        }
#endif
        dp->dpc_regs[DPC_CLOCK_REG] = 0;
    }
}


void init_rdp(struct rdp_core* dp,
              struct rsp_core* sp,
              struct mi_controller* mi,
              struct memory* mem,
              struct rdram* rdram,
              struct r4300_core* r4300)
{
    dp->sp = sp;
    dp->mi = mi;
    dp->vi_regs = NULL;
    dp->sample_bus = NULL;
    dp->bus_context = NULL;
    dp->instruction_timing = 1;
#ifdef __LIBRETRO__
    dp->instruction_timing = renderer_component_timing();
#endif

    init_fb(&dp->fb, mem, rdram, r4300);
    dp->fb.timing = &dp->timing;
}

void poweron_rdp(struct rdp_core* dp)
{
    memset(dp->dpc_regs, 0, DPC_REGS_COUNT*sizeof(uint32_t));
    memset(dp->dps_regs, 0, DPS_REGS_COUNT*sizeof(uint32_t));
    memset(&dp->tmem_test, 0, sizeof(dp->tmem_test));
    memset(&dp->span_test, 0, sizeof(dp->span_test));
    dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_START_GCLK;

    dp->do_on_unfreeze = 0;
    dp->clock_base = 0;
    dp->clock_offset = 0;
    dp->pipe_sync_deadline = 0;
    dp->pipe_sync_overhang = 0;
    dp->dma_end = dp->dma_beats = dp->dma_xbus = dp->dma_from_rsp = 0;
    dp->dma_quarters = 0;
    dp->command_count = dp->command_decoded = 0;
    dp->command_held = dp->command_stopped = 0;
    dp->command_source = NULL;
    memset(dp->command_release, 0, sizeof(dp->command_release));
    rdp_counters_reset(&dp->counters);
    memset(&dp->timing, 0, sizeof(dp->timing));
    dp->timing.right = dp->timing.bottom = 4095;

    poweron_fb(&dp->fb);
}


static uint32_t read_dpc(struct rdp_core* dp, unsigned reg, int from_rsp)
{
    int64_t now = 0;
    if (dp->fb.rdram && (reg == DPC_STATUS_REG || reg == DPC_CURRENT_REG)) {
        now = busy_now(dp, from_rsp);
        dpc_dma_advance(dp, now);
        dpc_fifo_retire(dp, now);
        if (reg == DPC_STATUS_REG && dp->instruction_timing) {
            /* CS exposes FIFO occupancy. TC's load-valid signal drives the
             * TMEM status bit and the same counter's busy interval. */
            uint32_t live = dp->command_count ? DPC_STATUS_CMD_BUSY : 0;
            for (size_t i = 0; i < dp->counters.work_count; i++) {
                const struct rdp_counter_interval* work = &dp->counters.work[i];
                if (work->begin > now) break;
                if (work->end > now && (work->mask & 4u)) {
                    live |= DPC_STATUS_TMEM_BUSY;
                    break;
                }
            }
            dp->dpc_regs[reg] = (dp->dpc_regs[reg] & ~(DPC_STATUS_CMD_BUSY | DPC_STATUS_TMEM_BUSY)) | live;
        }
    }
    if (reg == DPC_CLOCK_REG) dp->dpc_regs[reg] = dpc_clock_now(dp, from_rsp);
    read_busy(dp, reg, from_rsp);
    uint32_t value = dp->dpc_regs[reg];
#ifdef RDP_TIMING_OBSERVE_READ
    RDP_TIMING_OBSERVE_READ(reg, from_rsp, dp->mi->r4300->cp0.count_clock,
        dp->timing.deadline, value);
#endif
    return value;
}

void read_dpc_regs(void* opaque, uint32_t address, uint32_t* value)
{
    *value = read_dpc(opaque, dpc_reg(address), 0);
}

void read_rsp_dpc_regs(void* opaque, uint32_t address, uint32_t* value)
{
    *value = read_dpc(opaque, dpc_reg(address), 1);
}

static void write_dpc_regs_from(void* opaque, uint32_t address, uint32_t value, uint32_t mask, int from_rsp)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    uint32_t reg = dpc_reg(address);

    int64_t now = 0;
    if (dp->fb.rdram && (reg == DPC_START_REG || reg == DPC_END_REG || reg == DPC_STATUS_REG)) {
        now = busy_now(dp, from_rsp);
        dpc_dma_advance(dp, now);
    }

    switch(reg)
    {
    case DPC_STATUS_REG:
        update_dpc_status(dp, value & mask, from_rsp);
        return;
    case DPC_CURRENT_REG:
    case DPC_CLOCK_REG:
    case DPC_BUFBUSY_REG:
    case DPC_PIPEBUSY_REG:
    case DPC_TMEM_REG:
        return;
    }

    switch(reg)
    {
    case DPC_START_REG:
        if (!(dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_START_VALID))
        {
            masked_write(&dp->dpc_regs[reg], value, mask);
            dp->dpc_regs[reg] &= 0x00fffff8;
        }
        dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_START_VALID;
        break;
    case DPC_END_REG: {
        /* A new range can take over the fetch cursor while a terminal
         * FullSync still owns dispatch. The words ahead of the fence are
         * already decoded. Allow a FIFO turn to retire them, then prefetch
         * the successor into the stopped shuffler until another END. */
        int terminal = dp->fb.rdram && dp->instruction_timing && dp->mi->r4300->cache_timing &&
            (dp->dpc_regs[DPC_STATUS_REG] & (DPC_STATUS_START_VALID | DPC_STATUS_DMA_BUSY |
                DPC_STATUS_FREEZE)) == DPC_STATUS_START_VALID &&
            dp->pipe_sync_deadline > 0 && dp->pipe_sync_deadline * 4 - dp->pipe_sync_overhang > now &&
            !dp->command_stopped && dp->command_count > DPC_REQUEST_LIMIT &&
            dp->command_count == dp->command_decoded;
        masked_write(&dp->dpc_regs[reg], value, mask);
        dp->dpc_regs[reg] &= 0x00fffff8;
        if (dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_START_VALID) {
            if (dp->fb.rdram && (dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_DMA_BUSY))
                dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_END_VALID;
            else dpc_latch_start(dp);
        } else {
            dp->dma_end = dp->dpc_regs[DPC_END_REG];
        }
        if (!(dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) ||
            (dp->fb.rdram && dp->instruction_timing && dp->mi->r4300->cache_timing)) {
            dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_START_GCLK | DPC_STATUS_PIPE_BUSY;
            dp->pipe_sync_deadline = -1;
            dp->pipe_sync_overhang = 0;
            if (dp->fb.rdram) {
                if (terminal) {
                    dp->command_stopped = 1;
                    /* Bound the handoff by one full FIFO of RI grants. */
                    int64_t turn = now + 3 * DPC_FIFO_WORDS * 18;
                    for (unsigned i = 0; i < dp->command_decoded; ++i)
                        if (dp->command_release[i] > turn)
                            dp->command_release[i] = turn;
                } else if (dp->command_stopped && !(dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE)) {
                    dpc_resume_commands(dp, now);
                    dpc_dma_advance(dp, now);
                }
                dpc_dma_submit(dp, from_rsp, now);
            } else process_dpc_commands(dp, from_rsp);
        }
        break;
    }
    }
}

void write_dpc_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    write_dpc_regs_from(opaque, address, value, mask, 0);
}

void write_rsp_dpc_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    write_dpc_regs_from(opaque, address, value, mask, 1);
}

void read_dps_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    uint32_t reg = dps_reg(address);

    if (reg == DPS_TBIST_REG) {
        cp0_update_count(dp->mi->r4300);
        rcp_bist_update(&dp->tmem_test, &dp->dps_regs[reg], dp->mi->r4300->cp0.count_clock);
    }
    if (reg == DPS_BUFTEST_DATA_REG)
        *value = rcp_span_read(&dp->span_test, dp->dps_regs[DPS_BUFTEST_ADDR_REG]);
    else
        *value = dp->dps_regs[reg];
}

void write_dps_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    uint32_t reg = dps_reg(address);

    switch (reg) {
    case DPS_TBIST_REG:
        cp0_update_count(dp->mi->r4300);
        rcp_bist_write(&dp->tmem_test, &dp->dps_regs[reg], dp->mi->r4300->cp0.count_clock,
            8, value, mask);
        break;
    case DPS_TEST_MODE_REG:
        masked_write(&dp->dps_regs[reg], value, mask & 3);
        break;
    case DPS_BUFTEST_ADDR_REG:
        masked_write(&dp->dps_regs[reg], value, mask & 0x7f);
        break;
    case DPS_BUFTEST_DATA_REG:
        rcp_span_write(&dp->span_test, dp->dps_regs[DPS_BUFTEST_ADDR_REG],
            value, mask, dp->dps_regs[DPS_TEST_MODE_REG] & 1);
        break;
    }
}

void rdp_interrupt_event(void* opaque)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;

#ifdef RDP_TIMING_OBSERVE_QUEUE
    RDP_TIMING_OBSERVE_QUEUE(1, dp->mi->r4300->cp0.count_clock,
        0, dp->timing.deadline, dp->mi->regs[MI_INTR_REG] & MI_INTR_DP, 0);
#endif
    raise_rcp_interrupt(dp->mi, MI_INTR_DP);
}


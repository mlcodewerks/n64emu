

#include "rsp_core.h"
#include "rsp_timing.h"
#ifdef __LIBRETRO__
#include "renderer_options.h"
#endif

#include <string.h>

#include "device/memory.h"
#include "device/r4300/r4300_core.h"
#include "device/r4300/timing.h"
#include "device/rcp/rcp.h"
#include "device/rcp/rdp/rdp_core.h"
#include "device/rcp/rcp.h"
#include "device/rdram.h"
#include "main/main.h"
#if defined(PROFILE)
#include "main/profile.h"
#endif
#include "core/backend.h"
#include "core/log.h"
#include "rsp_ucode_capture.h"

/* The SP bus issues at most sixteen 64-bit beats per grant. */
static uint32_t sp_dma_chunk(const struct sp_dma* dma, uint32_t bytes_done, uint32_t* dram)
{
    uint32_t length = ((dma->length & 0xfff) | 7) + 1;
    uint32_t offset = bytes_done % length;
    *dram = (dma->dramaddr + bytes_done + bytes_done / length * ((dma->length >> 20) & 0xff8)) & 0xfffff8;
    uint32_t bytes = length - offset;
    uint32_t page = 2048 - (*dram & 2047);
    if (bytes > page) bytes = page;
    return bytes < 128 ? bytes : 128;
}

/* CPU requests include the MMIO handoff. After the first RI grant, the
 * sustained rates differ for reads and writes. Short rows cannot share
 * the rest of a grant with the next row. Use cumulative clocks so the
 * last chunk retires at the same deadline as the descriptor. */
static uint32_t sp_bus_clocks(const struct sp_dma *dma, uint32_t bytes)
{
    const uint32_t length = ((dma->length & 0xfff) | 7) + 1;
    const uint32_t beats = bytes / 8;
    const int write = dma->dir == SP_DMA_READ;
    uint32_t clocks = 18 + beats + ((beats - 1) * (write ? 11 : 14)) / 64;
    if (length < 128)
        clocks += ((bytes - 1) / length) * (write ? 8 : 13);
    return clocks;
}

/* Native SP requests bypass the CPU handoff. Short rows pay a new
 * address phase on each row. An RDRAM page boundary can also split a
 * single request, with an extra partial parcel if it is not aligned. */
static unsigned sp_native_clocks(const struct sp_dma* dma, unsigned bytes)
{
    unsigned length = (dma->length & 0xff8) + 8;
    unsigned beats = bytes / 8;
    unsigned write = dma->dir == SP_DMA_READ;
    unsigned single = !(dma->length & 0xff000);
    unsigned clocks = (write ? 10 : (single && length < 512 ? 9 : 14)) + beats +
        (beats - 1) * (write ? 11 : 14) / 64;
    if (length < 128)
        clocks += ((bytes - 1) / length) * (write ? 8 : 12);
    if (length >= 128) {
        unsigned offset = dma->dramaddr & 2047;
        unsigned first = bytes < length ? bytes : length;
        /* A streaming request can overlap part of the page turn with
         * delivery of the preceding 128-byte parcel. */
        unsigned recovery = single ? (length < 512 ? 10 : 12) : 5;
        clocks += ((offset + first - 1) / 2048) * (recovery + ((offset & 127) ? 8 : 0));
        /* Long rows turn the page within each row, even on a single
         * descriptor. Count only boundaries within the delivered prefix. */
        if (length > 2048 && bytes > length)
            clocks += ((bytes - 1) / length - 1 + (unsigned)((bytes - 1) % length >= 2048)) * recovery;
    }
    return clocks;
}

static void schedule_sp_dma_chunk(struct rsp_core* sp)
{
    const struct sp_dma* dma = &sp->fifo[0];
    uint32_t length = ((dma->length & 0xfff) | 7) + 1;
    uint32_t rows = ((dma->length >> 12) & 255) + 1;
    uint32_t address;
    uint32_t end = sp->dma_bytes_done + sp_dma_chunk(dma, sp->dma_bytes_done, &address);
    uint32_t payload = end / 8;
    uint32_t cycles;

    if (sp->dma_cycles == sp_native_clocks(dma, length * rows))
        cycles = sp_native_clocks(dma, end);
    else if (sp->dma_cycles == sp_bus_clocks(dma, length * rows))
        cycles = sp_bus_clocks(dma, end);
    else if (sp->dma_cycles == rsp_dma_transfer_cycles(length, rows))
        cycles = 8 + payload;
    else {
        /* Native writes retain their measured per-row issue interval. */
        uint32_t row_cycles = sp->dma_cycles / rows;
        cycles = end / length * row_cycles;
        if (end % length) cycles += row_cycles - (length - end % length) / 8;
    }

    struct cp0* cp0 = &sp->mi->r4300->cp0;
    struct r4300_core* cpu = sp->mi->r4300;
    if (cpu->cache_timing && sp->dma_cycles >= 4000 && rows > 1) {
        /* Distribute the correction over all parcels so the progress
         * registers and final BUSY transition use the same time base. */
        int load = ri_refresh_load(cpu->vi, sp->ri, dma->dir == SP_DMA_READ, 0);
        cycles += (int32_t)((int64_t)cycles * load / 65536);
    }
    sp->dma_next_quarters = sp->dma_start_quarters + (int64_t)cycles * 3;
    int64_t deadline = (sp->dma_next_quarters + 3) / 4;
    add_interrupt_event_count(cp0, RSP_DMA_EVT, cp0->regs[CP0_COUNT_REG] +
        (uint32_t)(deadline - cp0->count_clock));
}

static void start_sp_dma(struct rsp_core* sp, int64_t start, unsigned overhang, uint32_t cycles)
{
    const struct sp_dma* dma = &sp->fifo[0];
    uint32_t length = ((dma->length & 0xfff) | 7) + 1;
    uint32_t rows = ((dma->length >> 12) & 255) + 1;

    sp->dma_cycles = cycles ? cycles : rsp_dma_transfer_cycles(length, rows);
    sp->dma_bytes_done = 0;
    sp->dma_start_quarters = start * 4 - overhang;
    sp->dma_end_clock = start + rsp_count_ticks(sp->dma_cycles, overhang);
    sp->dma_end_overhang = rsp_count_overhang(sp->dma_cycles, overhang);
    if (sp->mi->r4300->cache_timing && sp->dma_cycles >= 4000 && rows > 1) {
        int load = ri_refresh_load(sp->mi->r4300->vi, sp->ri, dma->dir == SP_DMA_READ, 0);
        uint32_t adjusted = sp->dma_cycles + (int32_t)((int64_t)sp->dma_cycles * load / 65536);
        sp->dma_end_clock = start + rsp_count_ticks(adjusted, overhang);
        sp->dma_end_overhang = rsp_count_overhang(adjusted, overhang);
    }
    sp->regs[SP_MEM_ADDR_REG] = dma->memaddr;
    sp->regs[SP_DRAM_ADDR_REG] = dma->dramaddr;
    sp->regs[SP_RD_LEN_REG] = sp->regs[SP_WR_LEN_REG] = (dma->length & 0xff8ffff8) | (length - 8);
    sp->regs[SP_DMA_BUSY_REG] = 1;
    sp->regs[SP_STATUS_REG] |= SP_STATUS_DMA_BUSY;
    schedule_sp_dma_chunk(sp);
}

static void fifo_push(struct rsp_core* sp, uint32_t dir, uint32_t length)
{
    if (sp->regs[SP_DMA_FULL_REG]) return;
    struct sp_dma dma = { dir, length, sp->dma_mem_addr, sp->dma_dram_addr };
    if (sp->regs[SP_DMA_BUSY_REG]) {
        sp->fifo[1] = dma;
        sp->regs[SP_DMA_FULL_REG] = 1;
        sp->regs[SP_STATUS_REG] |= SP_STATUS_DMA_FULL;
    } else {
        sp->fifo[0] = dma;
        cp0_update_count(sp->mi->r4300);
        uint32_t bytes = ((length & 0xff8) + 8) * (((length >> 12) & 255) + 1);
        start_sp_dma(sp, sp->mi->r4300->cp0.count_clock, 0,
            sp->cycle_timing ? sp_bus_clocks(&dma, bytes) : 0);
    }
}

static void fifo_pop(struct rsp_core* sp)
{
    sp->dma_cycles = 0;
    sp->dma_next_quarters = 0;
    if (sp->regs[SP_DMA_FULL_REG]) {
        sp->fifo[0] = sp->fifo[1];
        sp->regs[SP_DMA_FULL_REG] = 0;
        sp->regs[SP_STATUS_REG] &= ~SP_STATUS_DMA_FULL;
        /* The next request starts at the preceding transfer's final edge. */
        const struct sp_dma* next = &sp->fifo[0];
        unsigned bytes = ((next->length & 0xff8) + 8) * (((next->length >> 12) & 255) + 1);
        start_sp_dma(sp, sp->dma_end_clock, sp->dma_end_overhang,
            sp->cycle_timing && sp->mi->r4300->cache_timing ? sp_native_clocks(next, bytes) : 0);
    } else {
        sp->regs[SP_DMA_BUSY_REG] = 0;
        sp->regs[SP_STATUS_REG] &= ~SP_STATUS_DMA_BUSY;
        sp->dma_end_overhang = 0;
    }
}

static int retire_sp_dma_chunk(struct rsp_core* sp)
{
    if (!sp->dma_cycles) {
        /* Old states already contain the data for the active descriptor. */
        fifo_pop(sp);
        return 0;
    }
    const struct sp_dma* dma = &sp->fifo[0];
    uint32_t ram;
    uint32_t bytes = sp_dma_chunk(dma, sp->dma_bytes_done, &ram);
    uint32_t offset = (dma->memaddr + sp->dma_bytes_done) & 0xfff;
    uint32_t bank = dma->memaddr & 0x1000;
    unsigned char* spmem = (unsigned char*)sp->mem + bank;
    unsigned char* dram = (unsigned char*)sp->ri->rdram->dram;
    size_t ram_size = sp->ri->rdram->dram_size;
    int to_rdram = dma->dir == SP_DMA_READ;

    /* Preserve any resident I-cache line before DMA replaces the backing
     * bytes. Framebuffer observers, on the other hand, need the new data. */
    uint32_t valid = ram < ram_size ? (uint32_t)(ram_size - ram) : 0;
    if (valid > bytes) valid = bytes;
    if (!to_rdram) rsp_dma_read_memory(sp, ram, bytes);
    else if (valid) invalidate_r4300_cached_code(sp->mi->r4300, ram, valid);
    if (bytes <= 4096 - offset && ram < ram_size && bytes <= ram_size - ram) {
        if (to_rdram) memcpy(dram + ram, spmem + offset, bytes);
        else memcpy(spmem + offset, dram + ram, bytes);
    } else {
        for (uint32_t i = 0; i < bytes; ++i) {
            uint32_t address = ram + i;
            uint32_t local = (offset + i) & 4095;
            if (!to_rdram) spmem[local] = address < ram_size ? dram[address] : 0;
            else if (address < ram_size) dram[address] = spmem[local];
        }
    }
    if (to_rdram && valid) post_framebuffer_write(&sp->dp->fb, ram, valid);
    if (valid) ri_access_bank(sp->ri, ram, to_rdram, sp->mi->r4300->cp0.count_clock);

    uint32_t length = ((dma->length & 0xfff) | 7) + 1;
    uint32_t rows = ((dma->length >> 12) & 255) + 1;
    uint32_t done = sp->dma_bytes_done += bytes;
    uint32_t row = done / length, remaining = length - done % length;
    uint32_t skip = (dma->length >> 20) & 0xff8;
    uint32_t address = dma->dramaddr + done + (row < rows ? row : rows - 1) * skip;
    int imem_changed = !to_rdram && bank != 0;
    sp->regs[SP_MEM_ADDR_REG] = bank | ((dma->memaddr + done) & 0xfff);
    sp->regs[SP_DRAM_ADDR_REG] = address & 0xffffff;
    sp->regs[SP_RD_LEN_REG] = sp->regs[SP_WR_LEN_REG] = (dma->length & 0xff800000) |
        (row < rows ? ((rows - row - 1) << 12) | (remaining - 8) : 0xff8);

    if (row < rows) {
        /* Scanout takes an RI slot between full DMEM read parcels. Shift
         * both endpoints so subsequent grants keep the same RCP phase. */
        struct r4300_core *cpu = sp->mi->r4300;
        if (!bank && !to_rdram && rows > 1 && bytes == 128 && cpu->cache_timing &&
            cpu->vi && cpu->vi->regs[VI_H_START_REG] && r4300_vi_bus_latency(cpu, ram, 1)) {
            /* Three service clocks plus the average slot alignment. */
            const unsigned quarters = 11;
            sp->dma_start_quarters += quarters;
            sp->dma_end_clock += (quarters + 3 - sp->dma_end_overhang) / 4;
            sp->dma_end_overhang = (sp->dma_end_overhang - quarters) & 3;
        }
        schedule_sp_dma_chunk(sp);
    }
    else {
        if (imem_changed)
            rsp_capture_imem((const unsigned char*)sp->mem + 0x1000,
                (const unsigned char*)sp->mem, dma->memaddr, dma->dramaddr,
                dma->length, sp->regs2[SP_PC_REG]);
        fifo_pop(sp);
    }
    return imem_changed;
}

int rsp_sync_native_dma(void* opaque, unsigned cycles)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    struct cp0* cp0 = &sp->mi->r4300->cp0;
    int64_t now = sp->slice_start_clock * 4 - sp->slice_overhang + (int64_t)cycles * 3;
    int imem_changed = 0;
    while (sp->regs[SP_DMA_BUSY_REG] &&
           (sp->dma_cycles ? sp->dma_next_quarters :
            sp->dma_end_clock * 4 - sp->dma_end_overhang) <= now &&
           get_event(&cp0->q, RSP_DMA_EVT)) {
        remove_event(&cp0->q, RSP_DMA_EVT);
        imem_changed |= retire_sp_dma_chunk(sp);
    }
    return imem_changed;
}

int rsp_queue_native_dma(void* opaque, unsigned reg, uint32_t value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    if (sp->regs[SP_DMA_FULL_REG]) return 1;
    if (reg == SP_MEM_ADDR_REG || reg == SP_DRAM_ADDR_REG) {
        write_rsp_regs(sp, reg * 4, value, UINT32_MAX);
        return 1;
    }
    uint32_t direction = reg == SP_WR_LEN_REG ? SP_DMA_READ : SP_DMA_WRITE;
    if (sp->regs[SP_DMA_BUSY_REG]) {
        fifo_push(sp, direction, value);
        return 1;
    }

    sp->fifo[0] = (struct sp_dma){direction, value, sp->dma_mem_addr, sp->dma_dram_addr};
    /* The inactive registers still provide the start addresses to the JIT's
     * duration estimator. */
    sp->regs[SP_MEM_ADDR_REG] = sp->dma_mem_addr;
    sp->regs[SP_DRAM_ADDR_REG] = sp->dma_dram_addr;
    return 0;
}

/* Raster work can be decoded well before the next SP request is issued.
 * A sustained DMEM stream takes RI grants from the unfinished part of
 * that work. Keep the FIFO, busy counters and terminal fence together. */
static void sp_delay_raster(struct rsp_core *sp, int64_t start, unsigned length)
{
    struct rdp_core *dp = sp->dp;
    if (!dp || !dp->instruction_timing || dp->timing.deadline <= start ||
        dp->timing.deadline > INT64_MAX / 4 || !sp->dma_end_clock ||
        start - sp->dma_end_clock > 32) return;
    const struct sp_dma *dma = &sp->fifo[0];
    if (dma->memaddr & 0x1000) return;
    struct r4300_core *cpu = sp->mi->r4300;
    struct cp0 *cp0 = &cpu->cp0;
    unsigned clocks = length / 8 + (length < 32 ? 6 : 4);
    if ((dma->dramaddr & 2047) + length > 2048) clocks += 9;
    if (cpu->vi && cpu->vi->regs[VI_H_START_REG] && r4300_vi_bus_latency(cpu, 0, 1))
        clocks += dma->dir == SP_DMA_READ ? (clocks + 3) / 4 : clocks / 8;
    unsigned ticks = (clocks * 3 + 2) / 4;
    const int64_t now = start * 4, stall = ticks * 4;
    dp->timing.deadline += ticks;
    for (unsigned i = 0; i < dp->command_decoded; ++i)
        if (dp->command_release[i] > now) dp->command_release[i] += stall;
    for (size_t i = 0; i < dp->counters.work_count; ++i) {
        struct rdp_counter_interval *w = &dp->counters.work[i];
        if (w->begin > now) w->begin += stall;
        if (w->end > now) w->end += stall;
    }
    if (dp->pipe_sync_deadline > start) {
        dp->pipe_sync_deadline += ticks;
        const unsigned *event = get_event(&cp0->q, DP_INT);
        if (event && (int32_t)(*event - cp0->regs[CP0_COUNT_REG]) > start - cp0->count_clock) {
            uint32_t due = *event + ticks;
            if (cp0->q.first->data.type == DP_INT) remove_interrupt_event(cp0);
            else remove_event(&cp0->q, DP_INT);
            add_interrupt_event_count(cp0, DP_INT, due);
        }
    }
}

void rsp_track_native_dma(void* opaque, unsigned first_cycle, unsigned last_cycle)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    int64_t start = sp->slice_start_clock + rsp_count_ticks(first_cycle, sp->slice_overhang);
    unsigned phase = rsp_count_overhang(first_cycle, sp->slice_overhang);
    cp0_update_count(sp->mi->r4300);
    uint32_t cycles = last_cycle - first_cycle;
    if (sp->cycle_timing) {
        const struct sp_dma* dma = &sp->fifo[0];
        unsigned length = (dma->length & 0xff8) + 8;
        unsigned rows = ((dma->length >> 12) & 255) + 1;
        /* The timed scheduler owns the native DMA, independent of the
         * instruction's provisional duration in the RSP backend. */
        if (sp->mi->r4300->cache_timing) {
            cycles = sp_native_clocks(dma, length * rows);
            if (rows == 1) {
                sp_delay_raster(sp, start, length);
                /* A scanout grant delays posted writes to RDRAM. */
                if (dma->dir == SP_DMA_READ && sp->dp &&
                    sp->dp->timing.deadline > start && sp->mi->r4300->vi &&
                    sp->mi->r4300->vi->regs[VI_H_START_REG] &&
                    r4300_vi_bus_latency(sp->mi->r4300, dma->dramaddr, 1))
                    start += length < 128 ? 4 : length / 64;
                /* Streaming page-sized parcels reuse the preceding request's
                 * setup. Align the return to a ten-CPU-clock grant slot,
                 * retaining the longer page turn for cold requests. */
                if (length >= 512 && length <= 2048 && sp->dma_end_clock &&
                    start - sp->dma_end_clock <= 32 && !(dma->memaddr & 0x1000)) {
                    int split = (dma->dramaddr & 2047) + length > 2048;
                    int wait = (int)((20 + phase - (start % 5) * 4) % 20);
                    int adjust = dma->dir == SP_DMA_WRITE ? wait - 9 - (split ? 28 : 0)
                                                         : split ? wait - 27 : 0;
                    int64_t grant = start * 4 - phase + adjust;
                    start = (grant + 3) / 4;
                    phase = (unsigned)-grant & 3;
                }
            }
            /* The first read request waits for an RI address slot. Carry
             * this phase through every parcel of the transfer. */
            if (dma->dir == SP_DMA_WRITE && rows == 1 && length < 512) {
                /* RI services a 64-byte burst in eight RCP clocks. */
                unsigned wait = (unsigned)(24 + phase - (start % 6) * 4) % 24;
                if (length < 128) {
                    if (start - sp->dma_end_clock > 32) wait += 12; /* closed page */
                    if (length >= 64) wait += 3; /* second half of the parcel */
                }
                start += (wait + 3 - phase) / 4;
                phase = (phase - wait) & 3;
            }
        }
        start_sp_dma(sp, start, phase, cycles);
    }
    else {
        /* Untimed native execution has already committed the transfer. */
        struct cp0* cp0 = &sp->mi->r4300->cp0;
        sp->regs[SP_DMA_BUSY_REG] = 1;
        sp->regs[SP_STATUS_REG] |= SP_STATUS_DMA_BUSY;
        sp->dma_end_clock = start + rsp_count_ticks(cycles, phase);
        sp->dma_end_overhang = rsp_count_overhang(cycles, phase);
        add_interrupt_event_count(cp0, RSP_DMA_EVT, cp0->regs[CP0_COUNT_REG] +
            (uint32_t)(sp->dma_end_clock - cp0->count_clock));
    }
}

static void update_sp_status(struct rsp_core* sp, uint32_t w)
{
    if ((w & 0x3) == 0x1) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_HALT;
    if ((w & 0x3) == 0x2) sp->regs[SP_STATUS_REG] |= SP_STATUS_HALT;

    if (w & 0x4) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_BROKE;

    if ((w & 0x18) == 0x8) clear_rcp_interrupt(sp->mi, MI_INTR_SP);
    if ((w & 0x18) == 0x10) signal_rcp_interrupt(sp->mi, MI_INTR_SP);

    if ((w & 0x60) == 0x20) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SSTEP;
    if ((w & 0x60) == 0x40) sp->regs[SP_STATUS_REG] |= SP_STATUS_SSTEP;
    if ((w & 0x180) == 0x80) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_INTR_BREAK;
    if ((w & 0x180) == 0x100) sp->regs[SP_STATUS_REG] |= SP_STATUS_INTR_BREAK;

    if ((w & 0x600) == 0x200) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG0;
    if ((w & 0x600) == 0x400) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG0;
    if ((w & 0x1800) == 0x800) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG1;
    if ((w & 0x1800) == 0x1000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG1;
    if ((w & 0x6000) == 0x2000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG2;
    if ((w & 0x6000) == 0x4000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG2;
    if ((w & 0x18000) == 0x8000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG3;
    if ((w & 0x18000) == 0x10000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG3;
    if ((w & 0x60000) == 0x20000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG4;
    if ((w & 0x60000) == 0x40000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG4;
    if ((w & 0x180000) == 0x80000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG5;
    if ((w & 0x180000) == 0x100000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG5;
    if ((w & 0x600000) == 0x200000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG6;
    if ((w & 0x600000) == 0x400000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG6;
    if ((w & 0x1800000) == 0x800000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG7;
    if ((w & 0x1800000) == 0x1000000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG7;

    /* A completed synchronous slice still owns the SP until its scheduled
     * completion. CLR_HALT/CLR_BROKE must not replay it before that event. */
    if (get_event(&sp->mi->r4300->cp0.q, SP_INT)) {
        if (sp->rsp_completion_status & RSP_PENDING_NATIVE) {
            /* The native slice already ran synchronously. Later CPU signal
             * writes take precedence over its deferred signal snapshot. */
            uint32_t touched = 0;
            for (unsigned i=0; i<8; i++) {
                unsigned command = (w >> (9 + 2*i)) & 3;
                if (command == 1 || command == 2) touched |= SP_STATUS_SIG0 << i;
            }
            sp->rsp_completion_status &= ~(touched << 16);
            /* Keep a wake-up that arrives while a native BREAK is pending.
             * Resume its post-BREAK PC at the deadline instead of discarding
             * CLR_HALT and subsequently stranding a persistent RSP queue. */
            if ((w & 3) == 1 && (sp->rsp_completion_status & SP_STATUS_HALT)) {
                sp->rsp_task_locked = 1;
                sp->mi->r4300->cp0.interrupt_unsafe_state |= INTR_UNSAFE_RSP;
            }
        }
        return;
    }
    if (!((w & 0x3) == 1) && !(w & 0x4) && !sp->rsp_task_locked)
        return;

    if (!(sp->regs[SP_STATUS_REG] & SP_STATUS_HALT))
        do_SP_Task(sp);
}

void init_rsp(struct rsp_core* sp,
              uint32_t* sp_mem,
              struct mi_controller* mi,
              struct rdp_core* dp,
              struct ri_controller* ri)
{
    sp->mem = sp_mem;
    sp->cycle_timing = 1;
#ifdef __LIBRETRO__
    sp->cycle_timing = renderer_component_timing();
#endif
    sp->mi = mi;
    sp->dp = dp;
    sp->ri = ri;
}

void poweron_rsp(struct rsp_core* sp)
{
    memset(sp->mem, 0, SP_MEM_SIZE);
    memset(sp->regs, 0, SP_REGS_COUNT*sizeof(uint32_t));
    memset(sp->regs2, 0, SP_REGS2_COUNT*sizeof(uint32_t));
    memset(&sp->imem_test, 0, sizeof(sp->imem_test));
    memset(sp->fifo, 0, SP_DMA_FIFO_SIZE*sizeof(struct sp_dma));

    sp->rsp_task_locked = 0;
    sp->dma_end_clock = 0;
    sp->dma_mem_addr = sp->dma_dram_addr = 0;
    sp->imem_write_end = 0;
    sp->dma_cycles = sp->dma_bytes_done = 0;
    sp->dma_start_quarters = sp->dma_next_quarters = 0;
    sp->dma_end_overhang = 0;
    sp->slice_start_clock = sp->slice_end_clock = 0;
    sp->slice_overhang = sp->clock_overhang = 0;
    sp->rsp_completion_status = 0;
    sp->mi->r4300->cp0.interrupt_unsafe_state &= ~INTR_UNSAFE_RSP;
    sp->regs[SP_STATUS_REG] = 1;
    sp->regs[SP_RD_LEN_REG] = 0xff8;
    sp->regs[SP_WR_LEN_REG] = 0xff8;
}


void read_rsp_mem(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t addr = rsp_mem_address(address);

    /* DMA owns the selected SP memory port until the descriptor retires.
     * A pending CPU read gets a grant at the descriptor boundary, before
     * the next queued transfer can overwrite the same word. */
    const struct sp_dma* dma = &sp->fifo[0];
    if (sp->dma_cycles && sp->regs[SP_DMA_BUSY_REG] &&
        !((address ^ dma->memaddr) & 0x1000) && sp->mi->r4300->cache_timing) {
        struct cp0* cp0 = &sp->mi->r4300->cp0;
        int64_t start = sp->dma_start_quarters;
        while (sp->dma_cycles && sp->dma_start_quarters == start &&
               get_event(&cp0->q, RSP_DMA_EVT)) {
            /* The scalar unit keeps running during a CPU stall. Its MFC0
             * may sample the current descriptor or queue a successor. */
            int64_t next = (sp->dma_next_quarters + 3) / 4;
            int issue = get_event(&cp0->q, SP_INT) && sp->slice_end_clock < next;
            int64_t until = (issue ? sp->slice_end_clock : next) - cp0->count_clock;
            if (until > 0)
                cp0_step_cycles(cp0, ((uint32_t)until << cp0_cpu_clock_shift(cp0)) - cp0->count_phase);
            if (issue) {
                remove_event(&cp0->q, SP_INT);
                rsp_interrupt_event(sp);
            } else {
                remove_event(&cp0->q, RSP_DMA_EVT);
                retire_sp_dma_chunk(sp);
            }
        }
    }
    *value = sp->mem[addr];
}

void write_rsp_mem(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t addr = rsp_mem_address(address);

    /* The SP memory bus ignores CPU byte enables. */
    sp->mem[addr] = value;
    /* Posted writes to the instruction port can still occupy the SP
     * interface when a following CPU status load samples it. */
    if (sp->cycle_timing && (address & 0x1000))
        sp->imem_write_end = sp->mi->r4300->cp0.count_clock + 14;
}


void read_rsp_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg(address);

    *value = sp->regs[reg];

    if (reg == SP_STATUS_REG && sp->cycle_timing &&
        sp->mi->r4300->cp0.count_clock < sp->imem_write_end)
        *value |= SP_STATUS_IO_FULL;

    if (reg == SP_SEMAPHORE_REG)
    {
        sp->regs[SP_SEMAPHORE_REG] = 1;
    }
}

void write_rsp_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg(address);

    switch(reg)
    {
    case SP_STATUS_REG:
        update_sp_status(sp, value & mask);
    case SP_DMA_FULL_REG:
    case SP_DMA_BUSY_REG:
        return;
    case SP_MEM_ADDR_REG:
    case SP_DRAM_ADDR_REG: {
        if (sp->regs[SP_DMA_FULL_REG]) return;
        uint32_t* latch = reg == SP_MEM_ADDR_REG ? &sp->dma_mem_addr : &sp->dma_dram_addr;
        mask &= reg == SP_MEM_ADDR_REG ? 0x1ff8 : 0xfffff8;
        masked_write(latch, value, mask);
        /* Address writes stage the next descriptor. Reads keep exposing
         * the active or most recently completed DMA cursor. */
        return;
    }
    case SP_RD_LEN_REG:
    case SP_WR_LEN_REG: {
        uint32_t length = (sp->regs[reg] & ~mask) | (value & mask);
        fifo_push(sp, reg == SP_RD_LEN_REG ? SP_DMA_WRITE : SP_DMA_READ, length);
        return;
    }
    case SP_SEMAPHORE_REG:
        sp->regs[SP_SEMAPHORE_REG] = 0;
        return;
    }
    masked_write(&sp->regs[reg], value, mask);
}


void read_rsp_regs2(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg2(address);

    if (reg == SP_IBIST_REG) {
        cp0_update_count(sp->mi->r4300);
        rcp_bist_update(&sp->imem_test, &sp->regs2[reg], sp->mi->r4300->cp0.count_clock);
    }
    *value = reg < SP_REGS2_COUNT ? sp->regs2[reg] : 0;

    if (reg == SP_PC_REG) {
        *value &= 0xffc;
        /* Sampling a running SP through the CPU register bus also
         * arbitrates with an outstanding DP transfer. Account for one
         * RCP clock on the memory side, preserving the SP issue rate. */
        struct rdp_core* dp = sp->dp;
        if (sp->rsp_task_locked && dp && dp->pipe_sync_deadline > 0 &&
            sp->mi->r4300->cache_timing && dp->timing.deadline == dp->pipe_sync_deadline) {
            struct cp0* cp0 = &sp->mi->r4300->cp0;
            cp0_update_count(sp->mi->r4300);
            unsigned *irq = get_event(&cp0->q, DP_INT);
            if (irq && dp->pipe_sync_deadline > cp0->count_clock &&
                (int32_t)(*irq - cp0->regs[CP0_COUNT_REG]) == dp->pipe_sync_deadline - cp0->count_clock) {
                if (dp->timing.clock_overhang < 3) {
                    unsigned next = *irq + 1;
                    remove_event(&cp0->q, DP_INT);
                    add_interrupt_event_count(cp0, DP_INT, next);
                    dp->pipe_sync_deadline = ++dp->timing.deadline;
                }
                dp->pipe_sync_overhang = dp->timing.clock_overhang = (dp->timing.clock_overhang + 1) & 3;
            }
        }
    }
}

void write_rsp_regs2(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg2(address);

    if (reg >= SP_REGS2_COUNT) return;
    if (reg == SP_IBIST_REG) {
        cp0_update_count(sp->mi->r4300);
        rcp_bist_write(&sp->imem_test, &sp->regs2[reg], sp->mi->r4300->cp0.count_clock,
            4, value, mask);
        return;
    }
    if (reg == SP_PC_REG)
        mask &= 0xffc;
    masked_write(&sp->regs2[reg], value, mask);
    /* A CPU PC write redirects execution, including while halted between a
     * single-stepped branch and its delay slot. Do not retain that branch. */
    if (reg == SP_PC_REG && mask) {
        sp->imem_write_end = 0;
        native_rsp_set_pc(sp->regs2[reg]);
    }
}

static void do_SP_Task_at(struct rsp_core* sp, int64_t start_clock, uint32_t overhang)
{
    sp->slice_start_clock = start_clock;
    sp->slice_overhang = overhang;
    uint32_t save_pc = sp->regs2[SP_PC_REG] & ~0xfff;

    uint32_t sp_delay_time;
    uint32_t executed_cycles = 0;
    uint32_t previous_status = sp->regs[SP_STATUS_REG];
    uint32_t previous_irq = sp->mi->regs[MI_INTR_REG] & MI_INTR_SP;
    int native_execution = 1;

    if (sp->mem[0xfc0/4] == 1)
    {
        framebuffer_prepare_gpu(&sp->dp->fb);

        //renderer_process_display_list();
        sp->regs2[SP_PC_REG] &= 0xfff;
#if defined(PROFILE)
        timed_section_start(TIMED_SECTION_GFX);
#endif
#ifdef N64EMU_USF
        /* Audio-only rips omit graphics microcode. Acknowledge discarded
         * startup display tasks through the decoder's existing DP stub. */
        if (!(previous_status & SP_STATUS_SSTEP) && sp->mem[0xfcc/4] <= 0x1000u) {
            sp->regs[SP_STATUS_REG] |= SP_STATUS_HALT | SP_STATUS_BROKE | SP_STATUS_SIG2;
            if (previous_status & SP_STATUS_INTR_BREAK) sp->mi->regs[MI_INTR_REG] |= MI_INTR_SP;
            signal_rcp_interrupt(sp->mi, MI_INTR_DP);
            native_execution = 0;
        } else
#endif
        executed_cycles = native_rsp_execute(0xffffffff);
#if defined(PROFILE)
        timed_section_end(TIMED_SECTION_GFX);
#endif
        sp->regs2[SP_PC_REG] |= save_pc;
        new_frame();

        sp_delay_time = 1000;

        protect_framebuffers(&sp->dp->fb);
    }
    else if (sp->mem[0xfc0/4] == 2)
    {
        //audio.processAList();
        sp->regs2[SP_PC_REG] &= 0xfff;
#if defined(PROFILE)
        timed_section_start(TIMED_SECTION_AUDIO);
#endif
        executed_cycles = native_rsp_execute(0xffffffff);
#if defined(PROFILE)
        timed_section_end(TIMED_SECTION_AUDIO);
#endif
        sp->regs2[SP_PC_REG] |= save_pc;

        sp_delay_time = 4000;
    }
    else
    {
        sp->regs2[SP_PC_REG] &= 0xfff;
        executed_cycles = native_rsp_execute(0xffffffff);
        sp->regs2[SP_PC_REG] |= save_pc;

        sp_delay_time = 0;
    }

#if defined(HAVE_PARALLEL_RSP)
    /* A wrapping IMEM stream repeatedly overwrites the instruction bank.
     * Estimate one fetch slot in five under sustained DMA. Taken-branch
     * redirects consume an issue clock without requesting another word. */
    const struct sp_dma* active = &sp->fifo[0];
    if (native_execution && sp->cycle_timing && sp->mi->r4300->cache_timing && sp->dma_cycles &&
        active->dir == SP_DMA_WRITE && (active->memaddr & 0x1000) &&
        ((active->length & 0xff8) + 8) * (((active->length >> 12) & 255) + 1) > 4096) {
        int64_t elapsed = start_clock * 4 - overhang - sp->dma_start_quarters;
        if (elapsed >= 0 && elapsed < (int64_t)sp->dma_cycles * 3) {
            unsigned remaining = sp->dma_cycles - (unsigned)elapsed / 3;
            unsigned redirects = native_rsp_redirect_cycles();
            unsigned fetches = executed_cycles > redirects ? executed_cycles - redirects : 0;
            if (fetches > remaining / 5) fetches = remaining / 5;
            executed_cycles += fetches * 4;
        }
    }
    uint32_t task_ticks = rsp_count_ticks(executed_cycles, overhang);
    if (sp->cycle_timing) sp_delay_time = task_ticks;
#endif
    uint32_t current_irq = sp->mi->regs[MI_INTR_REG] & MI_INTR_SP;
    if (sp->cycle_timing) sp->rsp_completion_status = 0;
    sp->rsp_task_locked = 0;
    sp->mi->r4300->cp0.interrupt_unsafe_state &= ~INTR_UNSAFE_RSP;
    if ((sp->regs[SP_STATUS_REG] & SP_STATUS_HALT) == 0)
    {
        sp->rsp_task_locked = 1;
        sp->mi->r4300->cp0.interrupt_unsafe_state |= INTR_UNSAFE_RSP;
        cp0_update_count(sp->mi->r4300);
        if (!sp_delay_time && (!sp->cycle_timing || !executed_cycles)) sp_delay_time = 64;
    }
    else
    {
        sp->rsp_completion_status = sp->regs[SP_STATUS_REG] & (SP_STATUS_HALT | SP_STATUS_BROKE);
        cp0_update_count(sp->mi->r4300);
        if ((!sp->cycle_timing || !previous_irq) &&
            (sp->regs[SP_STATUS_REG] & SP_STATUS_INTR_BREAK) &&
            (sp->mi->regs[MI_INTR_REG] & MI_INTR_SP))
        {
            clear_rcp_interrupt(sp->mi, MI_INTR_SP);
            if ((sp->mi->regs[MI_INTR_REG] & sp->mi->regs[MI_INTR_MASK_REG]) == 0)
                remove_event(&sp->mi->r4300->cp0.q, CHECK_INT);
        }
    }

    if (sp->cycle_timing) {
        /* CPU task handoffs must not see SIG/IRQ completion before the
         * emulated clocks elapse. Keep unrelated CPU signal writes intact. */
        uint32_t changed = (previous_status ^ sp->regs[SP_STATUS_REG]) & RSP_PENDING_SIGNALS;
        sp->rsp_completion_status |= (changed << 16) | (sp->regs[SP_STATUS_REG] & changed);
        sp->regs[SP_STATUS_REG] = (sp->regs[SP_STATUS_REG] & ~changed) | (previous_status & changed);
        if (!previous_irq && current_irq) {
            sp->rsp_completion_status |= RSP_PENDING_IRQ_SET;
            clear_rcp_interrupt(sp->mi, MI_INTR_SP);
        } else if (previous_irq && !current_irq) {
            sp->rsp_completion_status |= RSP_PENDING_IRQ_CLEAR;
            signal_rcp_interrupt(sp->mi, MI_INTR_SP);
        }
    }
    if (native_execution) sp->rsp_completion_status |= RSP_PENDING_NATIVE;
    /* BROKE is sticky and does not prevent CLR_HALT from restarting the SP.
     * Hide only newly produced completion bits until their guest deadline. */
    sp->regs[SP_STATUS_REG] = (sp->regs[SP_STATUS_REG] & ~(SP_STATUS_BROKE | SP_STATUS_HALT)) |
        (previous_status & SP_STATUS_BROKE);

    struct cp0* cp0 = &sp->mi->r4300->cp0;
    sp->clock_overhang = sp->cycle_timing ? rsp_count_overhang(executed_cycles, overhang) : 0;
    sp->slice_end_clock = (sp->cycle_timing ? start_clock : cp0->count_clock) + sp_delay_time;
    add_interrupt_event_count(cp0, SP_INT, cp0->regs[CP0_COUNT_REG] +
        (uint32_t)(sp->slice_end_clock - cp0->count_clock));
}

void do_SP_Task(struct rsp_core* sp)
{
    cp0_update_count(sp->mi->r4300);
    /* Releasing HALT fills the scalar pipeline before the first issue.
     * Continuations resume via do_SP_Task_at without repeating startup. */
    unsigned startup = sp->cycle_timing && sp->mi->r4300->cache_timing ? 3 : 0;
    do_SP_Task_at(sp, sp->mi->r4300->cp0.count_clock + startup, 0);
}

void rsp_interrupt_event(void* opaque)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;

    uint32_t pending = sp->rsp_completion_status;
    uint32_t changed = (pending >> 16) & RSP_PENDING_SIGNALS;
    sp->regs[SP_STATUS_REG] = (sp->regs[SP_STATUS_REG] & ~changed) | (pending & changed);
    sp->rsp_completion_status &= SP_STATUS_HALT | SP_STATUS_BROKE;
    if (pending & RSP_PENDING_IRQ_CLEAR)
        clear_rcp_interrupt(sp->mi, MI_INTR_SP);
    if (sp->rsp_task_locked)
    {
        if (pending & RSP_PENDING_IRQ_SET) signal_rcp_interrupt(sp->mi, MI_INTR_SP);
        /* CPU instruction/service lateness is not RSP execution time. */
        do_SP_Task_at(sp, sp->slice_end_clock, sp->clock_overhang);
        return;
    }

    sp->regs[SP_STATUS_REG] |= sp->rsp_completion_status & (SP_STATUS_HALT | SP_STATUS_BROKE);

    /* A timed native slice has already sampled the BREAK enable. Reading
     * STATUS again here would apply a subsequent MTC0 retroactively. */
    if ((pending & RSP_PENDING_IRQ_SET) ||
        ((!sp->cycle_timing || !(pending & RSP_PENDING_NATIVE)) &&
         (sp->rsp_completion_status & SP_STATUS_BROKE) &&
         (sp->regs[SP_STATUS_REG] & SP_STATUS_INTR_BREAK)))
    {
        raise_rcp_interrupt(sp->mi, MI_INTR_SP);
    }
}

void rsp_end_of_dma_event(void* opaque)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    if (sp->regs[SP_DMA_BUSY_REG]) retire_sp_dma_chunk(sp);
}

void rsp_rebase_dma(struct rsp_core* sp)
{
    struct cp0* cp0 = &sp->mi->r4300->cp0;
    sp->dma_mem_addr = sp->regs[SP_MEM_ADDR_REG];
    sp->dma_dram_addr = sp->regs[SP_DRAM_ADDR_REG];
    sp->dma_cycles = sp->dma_bytes_done = 0;
    sp->dma_start_quarters = sp->dma_next_quarters = 0;
    sp->dma_end_clock = cp0->count_clock;
    sp->dma_end_overhang = 0;
    sp->slice_start_clock = sp->slice_end_clock = cp0->count_clock;
    sp->slice_overhang = 0;
    for (struct node* e = cp0->q.first; e; e = e->next) {
        if (e->data.type == RSP_DMA_EVT) sp->dma_end_clock = e->data.deadline;
        if (e->data.type == SP_INT) sp->slice_end_clock = e->data.deadline;
    }
}

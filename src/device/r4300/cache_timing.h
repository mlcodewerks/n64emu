#ifndef N64EMU_R4300_CACHE_TIMING_H
#define N64EMU_R4300_CACHE_TIMING_H
#include "device/memory.h"
#include "device/rcp/rcp.h"
#include "device/rdram.h"
#include "memory_timing.h"
#include "interrupt.h"
#include "jit_runtime.h"
#include <string.h>

#include "device/rcp/rdp/rdp_core.h"
#include "device/rcp/rsp/rsp_core.h"
/* External service is specified in stock CPU clocks. A faster CPU waits
 * more of its own cycles for the same memory or RCP transaction. */
static osal_force_inline unsigned r4300_bus_cycles(const struct r4300_core* r, unsigned clocks)
{
    return clocks << (cp0_cpu_clock_shift(&r->cp0) - 1);
}

/* Use the scheduler clock consistently in C and native paths. The RDP
 * deadline is a coarse busy estimate and can include queued work. */
static osal_force_inline unsigned r4300_icache_fill_cycles(const struct r4300_core *r)
{
    const struct rdp_core *dp = r->vi ? r->vi->dp : NULL;
    unsigned cycles = R4300_ICACHE_FILL_IDLE_CYCLES;
    if (dp && dp->timing.deadline > r->cp0.count_clock)
        cycles = dp->timing.cycle_type == 3 ? R4300_ICACHE_FILL_RECT_CYCLES
                                            : R4300_ICACHE_FILL_BUSY_CYCLES;
    return r4300_bus_cycles(r, cycles);
}
/* A resident D-cache access shares the instruction's issue clock. */
enum { R4300_DCACHE_HIT_CYCLES = 0 };
static osal_force_inline unsigned r4300_dcache_hit_cycles(unsigned compatibility)
{
    /* Both cached profiles model dependent consumers with the LDI interlock;
     * charging a second hit clock would count the access twice. */
    (void)compatibility;
    return R4300_DCACHE_HIT_CYCLES;
}
#if defined(__GNUC__) || defined(__clang__)
#define R4300_CACHE_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define R4300_CACHE_NOINLINE __declspec(noinline)
#else
#define R4300_CACHE_NOINLINE
#endif

/* Ares CPU cache model: 16 KiB I-cache / 32-byte lines, 8 KiB D-cache /
 * 16-byte lines, direct mapped with virtual indices and physical tags.
 * I-cache fills use the shared idle/busy service estimates; native D-cache
 * fills cost 41 before VI arbitration. Compatibility fills and writebacks
 * cost 40 CPU cycles.
 * The cache keeps write-back contents. VI arbitration is a coarse surcharge;
 * shared CPU/RSP/RDP bus arbitration remains unmodeled. */
/* Keep the uncommon mapped-address scan out of every load/store handler. */
static R4300_CACHE_NOINLINE int r4300_mapped_access_cached_scan(struct r4300_core* r, uint32_t va)
{
    unsigned int i;
    for (i = 0; i < 32; ++i) {
        const struct tlb_entry* e = &r->cp0.tlb.entries[i];
        if (!e->g && e->asid != (r->cp0.regs[CP0_ENTRYHI_REG] & 255)) continue;
        if (e->v_even && va >= e->start_even && va <= e->end_even) return e->c_even != 2;
        if (e->v_odd && va >= e->start_odd && va <= e->end_odd) return e->c_odd != 2;
    }
    return 0;
}
static osal_force_inline int r4300_mapped_access_cached(struct r4300_core* r, uint32_t va)
{
    return r->jit ? r4300_jit_mapped_cached(r,va) : r4300_mapped_access_cached_scan(r,va);
}

static osal_force_inline int r4300_access_cached(struct r4300_core* r, uint32_t va)
{
    if ((va & 0xe0000000) == 0x80000000)
        return (r->cp0.regs[CP0_CONFIG_REG] & 7) != 2;
    if ((va & 0xe0000000) == 0xa0000000) return 0;
    return r4300_mapped_access_cached(r, va);
}

/* An older dirty-line writeback owns the memory bus before an IF miss
 * discovered at this issue boundary. Predict it without performing a TLB
 * refill or changing architectural state; the memory instruction still
 * performs its ordinary checks and transfer afterwards. */
static R4300_CACHE_NOINLINE int r4300_instruction_writeback(struct r4300_core* r, uint32_t op)
{
    unsigned major = op >> 26;
    if (major < 0x20) return 0;
    uint64_t effective = (uint64_t)r->regs[(op >> 21) & 31] + (uint64_t)(int64_t)(int16_t)op;
    uint32_t va = (uint32_t)effective, pa = va;
    uint32_t tag = r->dcache_tags[(va >> 4) & 511];
    if ((tag & 3) != 3) return 0;
    unsigned cache_op = (op >> 16) & 31;
    if (major == 0x2f && cache_op == 1) return 1;
    if ((va & UINT32_C(0xc0000000)) != UINT32_C(0x80000000)) {
        uint32_t map = r->cp0.tlb.LUT_r[va >> 12];
        if (!map) return 0;
        pa = (map & UINT32_C(0xfffff000)) | (va & 4095);
    }
    int hit = (tag & ~2u) == ((pa & UINT32_C(0x1ffff000)) | 1);
    if (major == 0x2f) {
        if (cache_op == 0x15 || cache_op == 0x19) return hit;
        return cache_op == 0x0d && !hit;
    }
    return !hit && r4300_access_cached(r, va);
}

/* The VR4300 instruction micro-TLB is a fully-associative two-entry cache of
 * 4 KiB JTLB translations. A hit is free; refilling a valid JTLB translation
 * costs three PClocks. Store the current LUT translation with the VPN so a
 * TLB rewrite cannot leave a stale micro-TLB hit in this boundary model. */
static osal_force_inline unsigned int r4300_itlb_access_cycles(struct r4300_core* r,
                                                               uint32_t vpn,
                                                               uint32_t map)
{
    unsigned int valid = r->pipeline_itlb_valid;
    unsigned int slot;

    if ((valid & 1) && r->pipeline_itlb_vpn[0] == vpn && r->pipeline_itlb_map[0] == map) {
        r->pipeline_itlb_lru = 1;
        return 0;
    }
    if ((valid & 2) && r->pipeline_itlb_vpn[1] == vpn && r->pipeline_itlb_map[1] == map) {
        r->pipeline_itlb_lru = 0;
        return 0;
    }

    if (!(valid & 1)) slot = 0;
    else if (!(valid & 2)) slot = 1;
    else slot = r->pipeline_itlb_lru & 1;

    r->pipeline_itlb_vpn[slot] = vpn;
    r->pipeline_itlb_map[slot] = map;
    r->pipeline_itlb_valid = valid | (1u << slot);
    r->pipeline_itlb_lru = slot ^ 1u;
    return 3;
}

static inline uint64_t r4300_cpu_clock(const struct r4300_core* r)
{
    return ((uint64_t)r->cp0.count_clock << cp0_cpu_clock_shift(&r->cp0)) + r->cp0.count_phase;
}
/* Coarse scanout arbitration. Cache-line transfers share the RDRAM bus;
 * uncached reads also pay the row turnaround when VI uses the same bank.
 * This calibrates the common costs, without modeling refresh outliers. */
static inline unsigned r4300_vi_bus_latency(const struct r4300_core* r,uint32_t pa,int line)
{
    const struct vi_controller* vi=r->vi;
    if(r->compat_issue_clock||!vi||(vi->regs[VI_STATUS_REG]&3)<2||!vi->field_ticks)return 0;
    uint32_t start=(vi->regs[VI_V_START_REG]>>16)&0x3ff,end=vi->regs[VI_V_START_REG]&0x3ff;
    uint32_t ticks = vi->field_ticks;
    uint64_t elapsed = r->cp0.count_clock > vi->field_start_count_clock ?
        (uint64_t)r->cp0.count_clock - (uint64_t)vi->field_start_count_clock : 0;
    uint32_t phase = (uint32_t)(elapsed < ticks ? elapsed : elapsed % ticks);
    uint32_t halflines = (vi->regs[VI_V_SYNC_REG] & 0x3ff) + 1;
    unsigned scan = phase <= UINT32_MAX / 1024 ? phase * halflines / ticks :
        (uint64_t)phase * halflines / ticks;
    if(scan<start||scan>=end)return 0;
    if(line)return R4300_VI_LINE_CYCLES;
    uint32_t row=(((scan-start)>>1)*(vi->regs[VI_Y_SCALE_REG]&0xfff)+((vi->regs[VI_Y_SCALE_REG]>>16)&0xfff))>>10;
    uint32_t address=(vi->regs[VI_ORIGIN_REG]&0xffffff)+row*vi->regs[VI_WIDTH_REG]*((vi->regs[VI_STATUS_REG]&3)==3?4:2);
    return ((address^pa)&0x700000)?0:R4300_VI_BANK_CYCLES;
}
static inline void r4300_icache_fill_wait(struct r4300_core* r)
{
    if(r->compat_issue_clock||!r->icache_fill_index)return;
    uint64_t now=r4300_cpu_clock(r);
    if(r->icache_fill_end>now)cp0_step_cycles(&r->cp0,(unsigned)(r->icache_fill_end-now));
    r->icache_fill_index=0;
}
static inline void r4300_write_buffer_drain(struct r4300_core* r)
{
    if (r->write_buffer_count && (!r->compat_issue_clock || r->write_buffer_pending))
        r4300_write_buffer_wait(r);
}

static inline int r4300_can_post_rdram_write(const struct r4300_core* r,
    uint32_t address, unsigned size)
{
    if (address >= UINT32_C(0x00800000)) return 0;
    const struct mem_handler* handler = mem_get_handler(r->mem, address);
    const struct rdram* ram;
    if (handler->write32 == write_rdram_dram)
        ram = (const struct rdram*)handler->opaque;
    else if (handler->write32 && handler->write32 == r->mem->cpu_notification.write32)
        ram = r->rdram;
    else return 0;
    return ram && address + size <= ram->dram_size;
}

static inline void r4300_dcache_writeback(struct r4300_core* r, uint32_t va)
{
    r4300_icache_fill_wait(r);
    r4300_write_buffer_drain(r);
    unsigned index = (va >> 4) & 511;
    uint32_t pa = (r->dcache_tags[index] & 0x1ffff000) | (va & 0xff0);
    /* A cache flush can reuse the open row for the next contiguous line.
     * Overlap four RI clocks of address setup with the posted write. */
    unsigned cycles = R4300_DCACHE_WRITEBACK_CYCLES;
    if (!r->compat_issue_clock && (pa & 1023) && r->dcache_refill_end &&
        r->dcache_refill_row == (R4300_WRITEBACK_GRANT | ((pa - 16) >> 4)) &&
        2 * r4300_cpu_clock(r) - r->dcache_refill_end <= r4300_bus_cycles(r, 32))
        cycles -= 6;
    cp0_step_cycles(&r->cp0, r4300_bus_cycles(r, cycles));
    r->dcache_refill_row = R4300_WRITEBACK_GRANT | (pa >> 4);
    r->dcache_refill_end = 2 * r4300_cpu_clock(r);
    if (r->jit) invalidate_r4300_cached_code(r, pa, 16);
    const struct mem_handler* handler = mem_get_handler(r->mem, pa);
    struct rdram* ram = (struct rdram*)handler->opaque;
    unsigned word = rdram_dram_address(pa);
    if (handler->write32 == write_rdram_dram && ram && (uint64_t)word + 4 <= ram->dram_size / 4)
        memcpy(ram->dram + word, r->dcache_words[index], 16);
    else for (unsigned i = 0; i < 4; ++i)
        mem_write32(mem_get_handler(r->mem, pa), pa + i * 4, r->dcache_words[index][i], ~0u);
    r->dcache_tags[index] &= ~2u;
}

/* Bit 30 distinguishes a SysAD uncached grant from a line fill. Both
 * use the saved RI row and completion time, but only fills allocate. */
static inline unsigned r4300_icache_read_cycles(const struct r4300_core* r, uint32_t pa)
{
    unsigned cycles = r4300_icache_fill_cycles(r);
    /* The base grant includes address handoff. Only a different row in
     * the same bank needs an additional precharge and activation. */
    if (!r->compat_issue_clock && (r->dcache_refill_row & R4300_UNCACHED_GRANT) &&
        r->dcache_refill_end && 2 * r4300_cpu_clock(r) - r->dcache_refill_end <=
            r4300_bus_cycles(r, R4300_ICACHE_GRANT_WINDOW)) {
        unsigned changed = ((r->dcache_refill_row & 8191) >> 1) ^ ((pa & 0x1fffffff) >> 11);
        if (changed && changed < 512)
            cycles += r4300_bus_cycles(r, R4300_ICACHE_ROW_CYCLES);
    }
    return cycles;
}

/* RI uses horizontal sync even when VI has no active field. A cache
 * refill overlaps ten RCP clocks of setup. An uncached request that
 * loses the grant must wait for the next address and data phases. */
static inline unsigned r4300_refresh_wait(const struct r4300_core *r, int cached)
{
    const struct vi_controller *vi = r->vi;
    const struct ri_controller *ri = r->sp ? r->sp->ri : NULL;
    if (!vi || !vi->clock || !ri) return 0;
    unsigned reg = ri->regs[RI_REFRESH_REG];
    if (!(reg & 0x20000)) return 0;
    unsigned delay = ((reg >> (reg & 0x40000 ? 0 : 8)) & 255) + 1;
    if (cached && delay <= 10) return 0;
    /* Retain fractional video ticks across the clock conversion. Rounding
     * to a pixel before testing a grant can shift it by two CPU clocks. */
    const uint64_t line = UINT64_C(46875000) * vi_horizontal_period(vi);
    const uint64_t elapsed = ((uint64_t)r->cp0.count_clock % line) * vi->clock % line;
    if (elapsed >= UINT64_C(46875000) * delay) return 0;
    unsigned phase = (unsigned)((elapsed * 4) / vi->clock) +
        ((r->cp0.count_phase * 4) >> cp0_cpu_clock_shift(&r->cp0));
    unsigned busy = (cached ? delay - 10 : delay) * 3;
    if (phase >= busy) return 0;
    if (cached) return busy - phase;
    /* Restart the ten-clock address phase on an RCP clock edge. */
    unsigned wait = busy - phase + 10 * 3;
    unsigned now = (unsigned)((uint64_t)r->cp0.count_clock % 3) +
        ((r->cp0.count_phase * 4) >> cp0_cpu_clock_shift(&r->cp0));
    return wait + (3 - (now + wait) % 3) % 3;
}

/* Approximate the RI grant for consecutive RDRAM line fills. A recent
 * open row avoids the four RCP clocks to switch rows. Requests line up
 * on the 62.5 MHz clock, so do not round every grant to a full CPU clock.
 * Write allocation must also merge the store into the returned line. */
static inline unsigned r4300_refill_cycles(struct r4300_core *r, uint32_t pa, int write,
                                          int replacing_dirty)
{
    const unsigned scale = r4300_bus_cycles(r, 1);
    const uint64_t now = r4300_cpu_clock(r) * 2;
    const uint64_t elapsed = now - r->dcache_refill_end;
    const unsigned rcp = 3 * scale;
    const uint32_t row = (pa & 0x1fffffff) >> 10;
    unsigned delay = R4300_DCACHE_FILL_CYCLES * 2 * scale;
    if (row >= 8192 || r->compat_issue_clock) {
        r->dcache_refill_end = 0;
        return r->compat_issue_clock ? R4300_COMPAT_DCACHE_FILL_CYCLES * scale : delay / 2;
    }
    /* Keep the previous grant's row, cache index and direction together.
     * Only back-to-back reads within one bank compete for its open page.
     * Rewriting the same slot lets the next fill overlap the posted data. */
    const uint32_t previous = r->dcache_refill_row;
    const uint32_t last = previous & 8191;
    const unsigned index = (pa >> 4) & 511;
    unsigned prev_index = (previous >> 13) & 511;
    const int dirty = previous >> 31;
    const int recent = !(previous & (R4300_UNCACHED_GRANT | R4300_WRITEBACK_GRANT)) &&
        r->dcache_refill_end && elapsed <= 512 * scale;
    const int conflict = recent && !write && !((last ^ row) >> 10) &&
        (row - last + 1u > 2u) && elapsed <= 12 * scale;
    unsigned phase = recent ? ((previous >> 23) & 7) : 0;
    if (recent && (replacing_dirty || (!dirty && row - last + 1u <= 2u))) {
        delay = (replacing_dirty || row == last ? 22 : 26) * rcp;
        /* An immediate request for the following line still has to
         * wait one RI clock for the previous line to retire. */
        if (!write && !replacing_dirty && row == last && elapsed <= 6 * scale &&
            index == ((prev_index + 1) & 511))
            delay += rcp;
        delay += (rcp - elapsed % rcp) % rcp;
        if (replacing_dirty && dirty && ((previous >> 13) & 511) == index && !write) {
            /* Alternating read/write phases overlap four or five RI clocks. */
            phase += 4;
            delay -= (phase >= 8 ? 5 : 4) * rcp;
        } else if (!write && (previous & (1u << 22)) && !replacing_dirty && row == last) {
            phase += 7;
            if (phase >= 8) delay += 2 * scale;
        } else if (replacing_dirty && !dirty && !write && elapsed <= 12 * scale) {
            phase += 3;
            if (phase >= 8) delay += rcp;
        }
    } else if (conflict) {
        unsigned distance = row > last ? row - last : last - row;
        delay += (distance > 64 ? 4 : 2) * scale;
    } else if (!write && recent && dirty && !((last ^ row) >> 10)) {
        delay += 2 * scale;
    }
    /* Linearly advancing into the next row can start setup early.
     * A non-sequential read must wait for the next RI address slot. */
    if (!write && recent && !dirty && !replacing_dirty && row != last &&
        index != prev_index && index != ((prev_index + 1) & 511) && elapsed > 12 * scale &&
        !((last ^ row) >> 10))
        delay = 26 * rcp + rcp - elapsed % rcp;
    /* Reallocating the same invalidated line can reuse its open write
     * address. Sequential stores still have to merge the returned data. */
    if (write && !(recent && !dirty && row == last && prev_index == index))
        delay += 3 * rcp;
    if (recent && row != last && ((last ^ row) >> 10) == 0 &&
        index != ((prev_index + 1) & 511)) {
        /* Alternating source and destination rows in one bank: a write
         * allocate needs the merge clock, and the next victim competes
         * with the preceding writeback unless it reuses the same slot. */
        if (write) delay += 2 * scale;
        if (replacing_dirty && dirty && prev_index != index)
            delay += 3 * rcp;
    }
    /* The closed-page and dirty-victim estimates already include refresh.
     * Only a streaming open-page grant uses the shorter base service. */
    if (!write && !dirty && !replacing_dirty &&
        (!recent || (row == last && index == ((prev_index + 1) & 511))))
        delay += scale * r4300_refresh_wait(r, 1);
    delay += 2 * scale * r4300_vi_bus_latency(r, pa, 1);
    r->dcache_refill_row = row | (index << 13) | ((unsigned)conflict << 22) |
        ((phase & 7) << 23);
    r->dcache_refill_end = now + delay;
    return (delay + 1) / 2;
}

static R4300_CACHE_NOINLINE void r4300_dcache_refill(struct r4300_core* r,
                                                   uint32_t va, uint32_t pa, int write)
{
    unsigned index = (va >> 4) & 511;
#ifndef N64EMU_USF
    uint32_t victim = (r->dcache_tags[index] & 0x1ffff000) | (va & 0xff0);
    uint32_t victim_words[4];
    int post_victim = 0;
#endif
    if ((r->dcache_tags[index] & 3) == 3) {
#ifndef N64EMU_USF
        post_victim = !r->compat_issue_clock && r4300_can_post_rdram_write(r, victim, 16);
        if (post_victim) memcpy(victim_words, r->dcache_words[index], sizeof(victim_words));
        else
#endif
            r4300_dcache_writeback(r, va);
    }
    r4300_icache_fill_wait(r);
    r4300_write_buffer_drain(r);
    cp0_step_cycles(&r->cp0, r4300_refill_cycles(r, pa, write, (r->dcache_tags[index] & 3) == 3));
    uint32_t line = pa & 0x1ffffff0;
    if (r->sp) ri_access_bank(r->sp->ri, line, 0, r->cp0.count_clock);
    const struct mem_handler* handler = mem_get_handler(r->mem, line);
    const struct rdram* ram = (const struct rdram*)handler->opaque;
    unsigned word = rdram_dram_address(line);
    if (handler->read32 == read_rdram_dram && ram && (uint64_t)word + 4 <= ram->dram_size / 4)
        memcpy(r->dcache_words[index], ram->dram + word, 16);
    else for (unsigned i = 0; i < 4; ++i)
        mem_read32(handler, line + i * 4, &r->dcache_words[index][i]);
    r->dcache_tags[index] = (pa & 0x1ffff000) | 1;
#ifndef N64EMU_USF
    if (post_victim) {
        /* The replacement read completes before the dirty victim goes out.
         * A 16-byte D-cache line occupies two doubleword FIFO entries.
         * A following clean read cannot reuse the incoming row after this
         * direction change. Consecutive dirty fills overlap the switch. */
        r->dcache_refill_row |= UINT32_C(0x80000000);
        unsigned service = r4300_bus_cycles(r, write ? 32 : 37);
        for (unsigned i = 0; i < 4; i += 2) {
            r4300_write_buffer_post(r, (service + (i == 0)) / 2, victim + i * 4,
                ((uint64_t)victim_words[i] << 32) | victim_words[i + 1], UINT64_MAX);
            r->write_buffer_data[r->write_buffer_count - 1].cache_writeback = 1;
        }
    }
#endif
}

/* RI alternates CPU reads with parcels of an active SP transfer. A CPU
 * grant delays subsequent parcels, never the one already in progress.
 * DMEM and IMEM have different port turnaround. During scanout or raster
 * work, part of the wait overlaps arbitration already charged elsewhere. */
static inline unsigned r4300_dma_read_latency(struct r4300_core* r, uint32_t physical, int stream)
{
    struct rsp_core* sp = r->sp;
    if (!sp || r->compat_issue_clock) return 0;
    const int raster = sp->dp && sp->dp->timing.deadline > r->cp0.count_clock;
    /* A fill streams framebuffer writes. With SP also requesting the bus,
     * the CPU shares the SP read grant instead of waiting for both clients. */
    if (!sp->dma_cycles || sp->dma_end_clock <= r->cp0.count_clock)
        return stream && raster && sp->dp->timing.cycle_type == 3 ? 20 : 0;
    const unsigned imem = sp->fifo[0].memaddr & 0x1000;
    const struct vi_controller* vi = r->vi;
    const int scanout = vi && vi->regs[VI_H_START_REG] && r4300_vi_bus_latency(r, 0, 1);
    const int same_bank = raster && !((physical ^ sp->dp->timing.fb_address) & 0x700000);
    unsigned wait = imem ? (scanout ? 19 : 17) : raster ? (same_bank ? 14 : 30) : scanout ? 27 : stream ? 31 : 38;
    unsigned grant = imem ? (scanout ? 22 : 17) : raster ? (same_bank ? 8 : 9) : scanout ? 9 : 10;
    /* A CPU read in the streaming SP bank takes priority and the SP
     * has to reopen its page when it regains the bus. */
    if (!imem && !raster && !scanout && sp->fifo[0].dir == SP_DMA_WRITE &&
        (sp->fifo[0].length & 0xff000) &&
        !((physical ^ sp->regs[SP_DRAM_ADDR_REG]) & 0x700000)) {
        wait = stream ? 28 : 22;
        grant = 18;
    }
    int64_t next = (sp->dma_next_quarters + 3) / 4;
    if (next < sp->dma_end_clock) {
        sp->dma_start_quarters += 4 * grant;
        sp->dma_end_clock += grant;
    }
    return wait;
}

/* A posted command releases the issuing instruction, but a subsequent
 * register access must wait for the handoff. VI can queue a second store.
 * The deadline is in CPU clocks, the return value in stock bus timings. */
static inline unsigned r4300_rcp_access_cycles(struct r4300_core* r, uint32_t physical, int write)
{
    const unsigned device = physical >> 20;
    const int post_vi = write && device == 0x44;
    const unsigned handoff = r4300_bus_cycles(r, 6);
    uint64_t now = r4300_cpu_clock(r);
    const uint64_t ready = now + (post_vi ? handoff : 0);
    if (r->rcp_write_end > ready) {
        cp0_step_cycles(&r->cp0, (unsigned)(r->rcp_write_end - ready));
        now = r4300_cpu_clock(r);
    }
    if (post_vi) {
        r->rcp_write_end = (r->rcp_write_end > now ? r->rcp_write_end : now) + handoff;
        return 0;
    }
    r->rcp_write_end = 0;
    if (physical < 0x04040000)
        return write ? (physical & 0x1000 ? 9 : 5) : 27;
    if (!write && device == 0x47 && !r->compat_issue_clock)
        return R4300_RCP_READ_CYCLES + 1; /* RI memory clock crossing */
    if (!r4300_accurate_rcp_timing(r)) {
        if (write) return R4300_RCP_WRITE_CYCLES;
        return device == 0x43 ? 11 : R4300_RCP_READ_CYCLES;
    }
    if (write) {
        /* MI accepts mask commands locally. An AI descriptor crosses
         * the interface before the next status or interrupt read. */
        if (device == 0x43 && mi_reg(r->mi, physical) == MI_INTR_MASK_REG)
            r->rcp_write_end = now + r4300_bus_cycles(r, 2);
        else if (device == 0x45 && ai_reg(physical) == AI_LEN_REG)
            r->rcp_write_end = now + r4300_bus_cycles(r, 12);
        else
            return R4300_RCP_WRITE_CYCLES;
        return 0;
    }

    /* Two RCP clocks span three stock CPU clocks. Use the issue time
     * after any outstanding write, independent of writable CP0 Count.
     * Accu64 PRP1 and the idle DPC pairs measure 22/21/21 clocks for
     * external reads and 11/10/11 for the local MI return. */
    const unsigned phase = (now >> (cp0_cpu_clock_shift(&r->cp0) - 1)) % 3;
    switch (device) {
    case 0x43: return 11 - (phase == 1);
    case 0x41: /* DPC */
    case 0x44: /* VI */
    case 0x46: /* PI */
        return R4300_RCP_READ_CYCLES + (phase == 0);
    default:   return R4300_RCP_READ_CYCLES;
    }
}

/* Return cacheability as well as charging the access, so callers do not repeat
 * the segment/config checks or mapped-address TLB scan. Keep the hit path
 * inline; the compiler can retain the larger refill/writeback paths as calls. */
static osal_force_inline int r4300_data_access_cycles_width(struct r4300_core* r, uint32_t va,
                                           uint32_t pa, int write, int cached, unsigned width)
{
    uint32_t* tag;
    uint32_t key;
    if (!r->cache_timing) {
#ifndef N64EMU_USF
        r4300_write_buffer_drain(r);
        uint32_t physical = pa & UINT32_C(0x1fffffff);
        if (!cached && physical >= UINT32_C(0x04000000) && physical < UINT32_C(0x05000000))
            cp0_step_cycles(&r->cp0, r4300_bus_cycles(r,
                write ? R4300_RCP_WRITE_CYCLES : R4300_RCP_READ_CYCLES));
        else if (physical < UINT32_C(0x00800000))
            cp0_step_cycles(&r->cp0, r4300_bus_cycles(r, r4300_off_ram_cycles(r->fast_memory_timing)));
#endif
        return 0;
    }
    if (!cached) {
        /* CEN64 fault.h: distinguish RCP's posted handoff from RAM reads. */
        uint32_t physical = pa & 0x1fffffff;
        unsigned cycles = R4300_UNCACHED_DATA_CYCLES;
        unsigned overlap = 0;
        unsigned row_turn = 0;
        int stream = 0;
        /* RCP register transactions use SysAD without occupying RDRAM. */
        if (physical < 0x00800000) {
            if (!write && (r->dcache_refill_row & R4300_UNCACHED_GRANT) &&
                r->dcache_refill_end && !r->write_buffer_count &&
                2 * r4300_cpu_clock(r) - r->dcache_refill_end <= r4300_bus_cycles(r, 12)) {
                /* Consecutive reads in different 2 KiB rows on one
                 * device pay a precharge and activate interval. */
                unsigned changed = (r->dcache_refill_row ^ (physical >> 10)) & 8191;
                if (changed >= 2 && changed < 1024) row_turn = width == 8 ? 7 : 9;
                stream = 2 * r4300_cpu_clock(r) - r->dcache_refill_end <= r4300_bus_cycles(r, 4);
                if (width == 4 && stream && changed < 1024) overlap = r4300_bus_cycles(r, 1);
            }
            r->dcache_refill_end = 0;
            r4300_icache_fill_wait(r);
            /* RI can accept the address of a read before a posted write
             * finishes. Turning around the same bank on a different page
             * leaves less of the read setup hidden behind that write. */
            if (!write && r->write_buffer_count) {
                unsigned i = r->write_buffer_count - 1;
                uint32_t diff = physical ^ r->write_buffer_data[i].address;
                unsigned setup = !(diff & 0x700000) && (diff & 0xff800) ? 7 : 25;
                uint64_t now = r4300_cpu_clock(r);
                if (r->write_buffer_end[i] > now) {
                    uint64_t left = r->write_buffer_end[i] - now;
                    overlap = r4300_bus_cycles(r, setup);
                    if (left < overlap) overlap = (unsigned)left;
                }
            }
        }
        r4300_write_buffer_drain(r);
        if (physical >= 0x04000000 && physical < 0x05000000) {
            cycles = r4300_rcp_access_cycles(r, physical, write);
        } else if (!write && (physical & 0xfffff800u) == 0x1fc00000u) {
            /* A serial read cannot start until the pending SI transfer
             * releases the PIF bus. Event deadlines use COUNT ticks. */
            const unsigned *end = get_event(&r->cp0.q, SI_INT);
            if (end) {
                uint32_t ticks = *end - r->cp0.regs[CP0_COUNT_REG];
                if ((int32_t)ticks > 0)
                    cp0_step_cycles(&r->cp0, r4300_bus_cycles(r, ticks * 2) - r->cp0.count_phase);
            }
            cycles = 1974 * 3 / 2;
        } else if (!write && physical < 0x00800000) {
            cycles = R4300_UNCACHED_READ_CYCLES + r4300_dma_read_latency(r, physical, stream);
            if (!r->compat_issue_clock && r->vi) {
                cycles += (r4300_refresh_wait(r, 0) + 1) / 2;
                cycles += r4300_vi_bus_latency(r, physical, 0);
                cycles += row_turn + (width == 8 ? 2 : 0);
                /* A doubleword arriving from SI takes a bus slot if
                 * the read straddles its transfer deadline. */
                const struct node *event = r->cp0.q.first;
                if (event && event->data.type == SI_INT &&
                    event->data.count - r->cp0.regs[CP0_COUNT_REG] < cycles / 2)
                    cycles += 6;
            }
        } else if (!write && (physical >> 20) == 0x3f && !r->compat_issue_clock) {
            /* RDRAM device registers return on the memory bus. */
            cycles = R4300_UNCACHED_READ_CYCLES + (width == 8);
        }
        cp0_step_cycles(&r->cp0, r4300_bus_cycles(r, cycles) - overlap);
        if (!write && physical < 0x00800000 && !r->compat_issue_clock && r->vi) {
            if (r->sp) ri_access_bank(r->sp->ri, physical, 0, r->cp0.count_clock);
            r->dcache_refill_row = R4300_UNCACHED_GRANT | (physical >> 10);
            r->dcache_refill_end = 2 * r4300_cpu_clock(r);
        }
        return 0;
    }
    tag = &r->dcache_tags[(va >> 4) & 511];
    key = (pa & 0x1ffff000) | 1;
    if ((*tag & ~2u) != key) {
        r4300_dcache_refill(r, va, pa, write);
    }
    if (write) *tag |= 2;
    return 1;
}

static osal_force_inline int r4300_data_access_cycles_explicit(struct r4300_core* r, uint32_t va,
                                                              uint32_t pa, int write, int cached)
{
    return r4300_data_access_cycles_width(r, va, pa, write, cached, 4);
}

static osal_force_inline int r4300_data_access_cycles(struct r4300_core* r, uint32_t va,
                                                    uint32_t pa, int write)
{
    return r4300_data_access_cycles_explicit(r, va, pa, write, r4300_access_cached(r, va));
}

static inline void r4300_icache_discard_shadow(struct r4300_core *r,unsigned index)
{
    uint32_t tag=r->icache_shadow_tags[index];
    if(tag && r->code_page_generation)++r->code_page_generation[(tag&0x1ffff000u)>>12];
    r->icache_shadow_tags[index]=0;
}
static inline void r4300_icache_materialize(struct r4300_core *r,unsigned index)
{
    uint32_t tag=r->icache_tags[index];
    if(!(tag&1) || r->icache_shadow_tags[index]==(tag|1))return;
    uint32_t address=(tag&0x1ffff000u)|((index&127)*32);
    memcpy(r->icache_shadow_words[index],mem_base_u32(r->mem->base,address),32);
    r->icache_shadow_tags[index]=tag|1;
}

/* A speculative fill is scheduled behind older writes, but its tag is
 * installed immediately. Build that line from RAM plus the preceding FIFO
 * entries, without advancing the CPU or making the stores visible to DMA. */
static inline void r4300_icache_forward_writes(struct r4300_core* r, unsigned index, uint32_t pa)
{
    const uint32_t line = pa & 0x1fffffe0u;
    for (unsigned i = 0; i < r->write_buffer_count; ++i) {
        for (unsigned j = 0; j < 2; ++j) {
            const uint32_t addr = r->write_buffer_data[i].address + j * 4;
            const uint32_t mask = r->write_buffer_data[i].mask[j];
            if (!mask || (addr & ~31u) != line) continue;
            r4300_icache_materialize(r, index);
            const unsigned word = (addr >> 2) & 7;
            masked_write(&r->icache_shadow_words[index][word], r->write_buffer_data[i].data[j], mask);
        }
    }
}

static osal_force_inline unsigned int r4300_fetch_cycles_internal(struct r4300_core* r, uint32_t va,int future)
{
    uint32_t pa = va;
    uint32_t* tag;
    uint32_t key;
    unsigned int cycles = 0;
    if (!r->cache_timing) return 0;
    int cached;
    if (r->pc_extension) {
        uint64_t effective = (r->pc_extension & UINT64_C(0xffffffff00000000)) | va;
        if (!r4300_translate_address64(r, effective, 2, &pa, &cached)) return 0;
        cycles += r4300_itlb_access_cycles(r, (uint32_t)(effective >> 12), pa & UINT32_C(0xfffff000));
    } else if ((va & 0xc0000000) != 0x80000000) {
        uint32_t page = r->cp0.tlb.LUT_r[va >> 12];
        if (!page) return 0; /* The dispatcher handles translation faults. */
        cycles += r4300_itlb_access_cycles(r, va >> 12, page & UINT32_C(0xfffff000));
        pa = (page & 0xfffff000) | (va & 0xfff);
    }
    if (!(r->pc_extension ? cached : r4300_access_cached(r, va))) {
        r4300_icache_fill_wait(r);
        r4300_write_buffer_drain(r);
        return cycles + r4300_bus_cycles(r, R4300_UNCACHED_FETCH_CYCLES);
    }
    tag = &r->icache_tags[(va >> 5) & 511];
    key = (pa & 0x1ffff000) | 1;
    if(!future&&r->icache_fill_index==((va>>5)&511)+1)r4300_icache_fill_wait(r);
    if (*tag != key) {
        r4300_icache_fill_wait(r);
        if(!future||r->compat_issue_clock)r4300_write_buffer_drain(r);
        r4300_icache_discard_shadow(r,(va>>5)&511);
        *tag = key;
#ifndef HAVE_N64EMUJIT
        /* The interpreter has no decoded-page invalidation hook to capture
         * the cached words before a later write to backing memory. */
        r4300_icache_materialize(r, (va >> 5) & 511);
#endif
        if(future&&!r->compat_issue_clock){
            if (r->write_buffer_pending)
                r4300_icache_forward_writes(r, (va >> 5) & 511, pa);
            uint64_t start=r4300_cpu_clock(r);
            if(r->write_buffer_count&&start<r->write_buffer_end[r->write_buffer_count-1])start=r->write_buffer_end[r->write_buffer_count-1];
            r->icache_fill_end=start+r4300_icache_read_cycles(r, pa);r->icache_fill_index=((va>>5)&511)+1;
            return cycles;
        }
        return cycles + r4300_icache_read_cycles(r, pa);
    }
    return cycles;
}
static osal_force_inline unsigned r4300_fetch_cycles(struct r4300_core* r,uint32_t va)
{return r4300_fetch_cycles_internal(r,va,0);}
static osal_force_inline void r4300_prefetch_access_cycles(struct r4300_core* r,uint32_t va)
{
    unsigned cycles=r4300_fetch_cycles_internal(r,va,1);
    if(cycles)cp0_step_cycles(&r->cp0,cycles);
}

static osal_force_inline void r4300_fetch_access_cycles(struct r4300_core* r, uint32_t va)
{
    unsigned int cycles = r4300_fetch_cycles(r, va);
    if (cycles) cp0_step_cycles(&r->cp0, cycles);
}

/* An index sweep posts whole lines to the four-entry write buffer. RI
 * can stream successive writebacks without another read turnaround. */
static R4300_CACHE_NOINLINE void r4300_index_writeback(struct r4300_core *r, uint32_t va)
{
#ifndef N64EMU_USF
    unsigned index = (va >> 4) & 511;
    uint32_t pa = (r->dcache_tags[index] & 0x1ffff000) | (va & 0xff0);
    if (!r->compat_issue_clock && r4300_can_post_rdram_write(r, pa, 16)) {
        const uint32_t *words = r->dcache_words[index];
        r->dcache_refill_end = 0;
        r4300_write_buffer_retire(r, r4300_cpu_clock(r));
        unsigned setup = 7;
        if (r->write_buffer_count) {
            uint32_t prev = r->write_buffer_data[r->write_buffer_count - 1].address;
            setup = ((pa ^ prev) & ~0x7ffu) ? 12 : 0;
        }
        r4300_write_buffer_post(r, r4300_bus_cycles(r, setup + 11), pa,
            ((uint64_t)words[0] << 32) | words[1], UINT64_MAX);
        r->write_buffer_data[r->write_buffer_count - 1].cache_writeback = 1;
        r4300_write_buffer_post(r, r4300_bus_cycles(r, 10), pa + 8,
            ((uint64_t)words[2] << 32) | words[3], UINT64_MAX);
        r->write_buffer_data[r->write_buffer_count - 1].cache_writeback = 1;
        return;
    }
#endif
    r4300_dcache_writeback(r, va);
}

static inline void r4300_cache_operation(struct r4300_core* r, unsigned op,
                                        uint32_t va, uint32_t pa)
{
    uint32_t* tag = (op & 1) ? &r->dcache_tags[(va >> 4) & 511]
                             : &r->icache_tags[(va >> 5) & 511];
    uint32_t key = (pa & 0x1ffff000) | 1;
    int hit = (*tag & ~2u) == key;
    if (!r->cache_timing) return;
    if (op == 0x14) {
        /* Explicit fills read RAM after all older posted stores. */
        r4300_icache_fill_wait(r);
        r4300_write_buffer_drain(r);
    }
    if (!(op&1) && (op==0 || op==8 || (op==0x10 && hit) || op==0x14)) {
        unsigned index=(va>>5)&511;
        r4300_icache_materialize(r,index);
        if(r->jit)invalidate_r4300_cached_code(r,(*tag&0x1ffff000u)|(va&0xfff),32);
        if(op==0x14)r4300_icache_discard_shadow(r,index);
    }
    switch (op) {
    case 0x00: *tag = key & ~1u; break;
    case 0x01:
        if (*tag & 1) {
            if (!r->compat_issue_clock) cp0_step_cycles(&r->cp0, 2);
            if (*tag & 2) { r4300_index_writeback(r, va); *tag |= 2; }
            *tag = (key & ~1u) | (*tag & 2);
        }
        break;
    case 0x04: case 0x05:
        r->cp0.regs[CP0_TAGLO_REG] = ((*tag & 0xfffff000) >> 4) |
            ((*tag & 1) ? ((op & 1) ? 0xc0 : 0x80) : 0);
        break;
    case 0x08: case 0x09:
        *tag = ((r->cp0.regs[CP0_TAGLO_REG] << 4) & 0xfffff000) |
            ((r->cp0.regs[CP0_TAGLO_REG] & 0x80) ? 1 : 0) |
            ((op & 1) ? (*tag & 2) : 0);
        if(!(op&1) && r->icache_shadow_tags[(va>>5)&511])
            r->icache_shadow_tags[(va>>5)&511]=*tag|1;
        break;
    case 0x0d:
        if (!hit && (*tag & 3) == 3) r4300_dcache_writeback(r, va);
        *tag = key | (hit ? (*tag & 2) : 0);
        break;
    case 0x10: case 0x11:
        if (hit) {
            /* Hit Invalidate D writes the matching tag after lookup. */
            if (op == 0x11 && !r->compat_issue_clock) cp0_step_cycles(&r->cp0, 2);
            *tag &= ~1u;
        }
        break;
    case 0x14: {
        /* Explicit Fill waits for a read grant without restarting a
         * stalled instruction stream. */
        unsigned cycles = r4300_icache_fill_cycles(r);
        unsigned limit = r4300_bus_cycles(r, R4300_ICACHE_FILL_RECT_CYCLES);
        cp0_step_cycles(&r->cp0, cycles < limit ? cycles : limit); *tag = key;
        r4300_icache_materialize(r,(va>>5)&511);
        break;
    }
    case 0x15:
        if (hit) {
            if (*tag & 2) { r4300_dcache_writeback(r, va); *tag |= 2; }
            *tag &= ~1u;
        }
        break;
    case 0x18:
        if (hit) {
            unsigned index = (va >> 5) & 511;
            r4300_icache_materialize(r, index);
            uint32_t line = (pa & UINT32_C(0x1fffffe0));
            if (r->jit) invalidate_r4300_cached_code(r, line, 32);
            for (unsigned i = 0; i < 8; ++i)
                mem_write32(mem_get_handler(r->mem, line), line + i * 4,
                    r->icache_shadow_words[index][i], ~UINT32_C(0));
            cp0_step_cycles(&r->cp0, r4300_icache_fill_cycles(r));
        }
        break;
    case 0x19:
        if (hit && (*tag & 2)) r4300_dcache_writeback(r, va);
        break;
    }
}
#undef R4300_CACHE_NOINLINE
#endif

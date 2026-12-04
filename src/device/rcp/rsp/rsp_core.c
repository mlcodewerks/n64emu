

#include "rsp_core.h"
#include "rsp_timing.h"
#ifdef __LIBRETRO__
#include "renderer_options.h"
#endif

#include <string.h>

#include "device/memory.h"
#include "device/r4300/r4300_core.h"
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

static void schedule_sp_dma(struct rsp_core* sp, int64_t start, unsigned overhang, uint32_t cycles)
{
    cp0_update_count(sp->mi->r4300);
    struct cp0* cp0 = &sp->mi->r4300->cp0;
    sp->dma_end_clock = start + rsp_count_ticks(cycles, overhang);
    sp->dma_end_overhang = rsp_count_overhang(cycles, overhang);
    add_interrupt_event_count(cp0, RSP_DMA_EVT, cp0->regs[CP0_COUNT_REG] +
        (uint32_t)(sp->dma_end_clock - cp0->count_clock));
}

static void do_sp_dma(struct rsp_core* sp, const struct sp_dma* dma, int64_t start, unsigned overhang)
{
    unsigned int l = dma->length;

    unsigned int length = ((l & 0xfff) | 7) + 1;
    unsigned int count = ((l >> 12) & 0xff) + 1;
    unsigned int skip = ((l >> 20) & 0xff8);

    unsigned int memaddr = dma->memaddr & 0xff8;
    unsigned int dramaddr = dma->dramaddr & 0xfffff8;

    unsigned char *spmem = (unsigned char*)sp->mem + (dma->memaddr & 0x1000);
    unsigned char *dram = (unsigned char*)sp->ri->rdram->dram;

    const int to_rdram = dma->dir == SP_DMA_READ;
    for (unsigned j = 0; j < count; ++j) {
        if (!to_rdram)
            rsp_dma_read_memory(sp, dramaddr, length);

        unsigned ram = dramaddr & 0xffffff, offset = memaddr & 0xfff;
        const size_t ram_size = sp->ri->rdram->dram_size;
        /* Both ends use the same byte lanes and are aligned to eight bytes. */
        if (length <= 0x1000 - offset && length <= 0x1000000 - ram &&
            ram < ram_size && length <= ram_size - ram) {
            if (to_rdram) memcpy(dram + ram, spmem + offset, length);
            else memcpy(spmem + offset, dram + ram, length);
        } else if (to_rdram) {
            for (unsigned i = 0; i < length; ++i) {
                unsigned address = ((dramaddr + i) ^ S8) & 0xffffff;
                if (address < ram_size)
                    dram[address] = spmem[((memaddr + i) ^ S8) & 0xfff];
            }
        } else {
            for (unsigned i = 0; i < length; ++i) {
                unsigned address = ((dramaddr + i) ^ S8) & 0xffffff;
                spmem[((memaddr + i) ^ S8) & 0xfff] = address < ram_size ? dram[address] : 0;
            }
        }
        if (to_rdram)
            rsp_dma_write_memory(sp, dramaddr, length);
        memaddr += length;
        dramaddr += length + (j + 1 < count ? skip : 0);
    }

    sp->regs[SP_MEM_ADDR_REG] = (dma->memaddr & 0x1000) | (memaddr & 0xfff);
    sp->regs[SP_DRAM_ADDR_REG] = dramaddr & 0xffffff;
    sp->regs[SP_RD_LEN_REG] = sp->regs[SP_WR_LEN_REG] = (l & 0xff800000) | 0xff8;

    if (dma->dir == SP_DMA_WRITE && (dma->memaddr & 0x1000))
        rsp_capture_imem((const unsigned char *)sp->mem + 0x1000,
            (const unsigned char *)sp->mem, dma->memaddr, dma->dramaddr,
            dma->length, sp->regs2[SP_PC_REG]);

    schedule_sp_dma(sp, start, overhang, rsp_dma_transfer_cycles(length, count));
}

static void fifo_push(struct rsp_core* sp, uint32_t dir)
{
    if (sp->regs[SP_DMA_FULL_REG])
    {
        core_log(CORE_LOG_WARNING, "RSP DMA attempted but FIFO queue already full.");
        return;
    }

    if (sp->regs[SP_DMA_BUSY_REG])
    {
        sp->fifo[1].dir = dir;
        sp->fifo[1].length = dir == SP_DMA_READ ? sp->regs[SP_WR_LEN_REG] : sp->regs[SP_RD_LEN_REG];
        sp->fifo[1].memaddr = sp->regs[SP_MEM_ADDR_REG];
        sp->fifo[1].dramaddr = sp->regs[SP_DRAM_ADDR_REG];
        sp->regs[SP_DMA_FULL_REG] = 1;
        sp->regs[SP_STATUS_REG] |= SP_STATUS_DMA_FULL;
    }
    else
    {
        sp->fifo[0].dir = dir;
        sp->fifo[0].length = dir == SP_DMA_READ ? sp->regs[SP_WR_LEN_REG] : sp->regs[SP_RD_LEN_REG];
        sp->fifo[0].memaddr = sp->regs[SP_MEM_ADDR_REG];
        sp->fifo[0].dramaddr = sp->regs[SP_DRAM_ADDR_REG];
        sp->regs[SP_DMA_BUSY_REG] = 1;
        sp->regs[SP_STATUS_REG] |= SP_STATUS_DMA_BUSY;

        cp0_update_count(sp->mi->r4300);
        do_sp_dma(sp, &sp->fifo[0], sp->mi->r4300->cp0.count_clock, 0);
    }
}

static void fifo_pop(struct rsp_core* sp)
{
    if (sp->regs[SP_DMA_FULL_REG])
    {
        sp->fifo[0].dir = sp->fifo[1].dir;
        sp->fifo[0].length = sp->fifo[1].length;
        sp->fifo[0].memaddr = sp->fifo[1].memaddr;
        sp->fifo[0].dramaddr = sp->fifo[1].dramaddr;
        sp->regs[SP_DMA_FULL_REG] = 0;
        sp->regs[SP_STATUS_REG] &= ~SP_STATUS_DMA_FULL;

        /* A queued transfer starts on the preceding DMA's RSP clock edge. */
        do_sp_dma(sp, &sp->fifo[0], sp->dma_end_clock, sp->dma_end_overhang);
    }
    else
    {
        sp->regs[SP_DMA_BUSY_REG] = 0;
        sp->regs[SP_STATUS_REG] &= ~SP_STATUS_DMA_BUSY;
        sp->dma_end_overhang = 0;
    }
}

int rsp_sync_native_dma(void* opaque, unsigned cycles)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    struct cp0* cp0 = &sp->mi->r4300->cp0;
    const int64_t now = sp->slice_start_clock + rsp_count_ticks(cycles, sp->slice_overhang);
    const unsigned phase = rsp_count_overhang(cycles, sp->slice_overhang);
    int imem_changed = 0;
    /* The CPU owns the same event. A native slice may reach the deadline
     * before the host returns to the CPU scheduler. */
    while (sp->regs[SP_DMA_BUSY_REG] &&
           (sp->dma_end_clock < now || (sp->dma_end_clock == now && sp->dma_end_overhang >= phase)) &&
           get_event(&cp0->q, RSP_DMA_EVT)) {
        if (sp->regs[SP_DMA_FULL_REG] && sp->fifo[1].dir == SP_DMA_WRITE && (sp->fifo[1].memaddr & 0x1000))
            imem_changed = 1;
        remove_event(&cp0->q, RSP_DMA_EVT);
        fifo_pop(sp);
    }
    return imem_changed;
}

int rsp_queue_native_dma(void* opaque, unsigned reg, uint32_t value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    if (sp->regs[SP_DMA_FULL_REG])
        return 1;

    const uint32_t direction = reg == SP_WR_LEN_REG ? SP_DMA_READ : SP_DMA_WRITE;
    if (sp->regs[SP_DMA_BUSY_REG]) {
        sp->regs[reg] = value;
        fifo_push(sp, direction);
        return 1;
    }

    sp->fifo[0] = (struct sp_dma){direction, value, sp->regs[SP_MEM_ADDR_REG], sp->regs[SP_DRAM_ADDR_REG]};
    return 0;
}

void rsp_track_native_dma(void* opaque, unsigned first_cycle, unsigned last_cycle)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    sp->regs[SP_DMA_BUSY_REG] = 1;
    sp->regs[SP_STATUS_REG] |= SP_STATUS_DMA_BUSY;
    const int64_t start = sp->slice_start_clock + rsp_count_ticks(first_cycle, sp->slice_overhang);
    const unsigned phase = rsp_count_overhang(first_cycle, sp->slice_overhang);
    schedule_sp_dma(sp, start, phase, last_cycle - first_cycle);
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
    memset(sp->fifo, 0, SP_DMA_FIFO_SIZE*sizeof(struct sp_dma));

    sp->rsp_task_locked = 0;
    sp->dma_end_clock = 0;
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

    *value = sp->mem[addr];
}

void write_rsp_mem(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t addr = rsp_mem_address(address);

    /* The SP memory bus ignores CPU byte enables. */
    sp->mem[addr] = value;
}


void read_rsp_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg(address);

    *value = sp->regs[reg];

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
    case SP_RD_LEN_REG:
    case SP_WR_LEN_REG:
        if (sp->regs[SP_DMA_FULL_REG]) return;
        break;
    }

    masked_write(&sp->regs[reg], value, mask);
    if (reg == SP_MEM_ADDR_REG) sp->regs[reg] &= 0x1ff8;
    if (reg == SP_DRAM_ADDR_REG) sp->regs[reg] &= 0xfffff8;

    switch(reg)
    {
    case SP_RD_LEN_REG:
        fifo_push(sp, SP_DMA_WRITE);
        break;
    case SP_WR_LEN_REG:
        fifo_push(sp, SP_DMA_READ);
        break;
    case SP_SEMAPHORE_REG:
        sp->regs[SP_SEMAPHORE_REG] = 0;
        break;
    }
}


void read_rsp_regs2(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg2(address);

    *value = reg < SP_REGS2_COUNT ? sp->regs2[reg] : 0;

    if (reg == SP_PC_REG)
        *value &= 0xffc;
}

void write_rsp_regs2(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg2(address);

    if (reg >= SP_REGS2_COUNT) return;
    if (reg == SP_PC_REG)
        mask &= 0xffc;
    masked_write(&sp->regs2[reg], value, mask);
    /* A CPU PC write redirects execution, including while halted between a
     * single-stepped branch and its delay slot. Do not retain that branch. */
    if (reg == SP_PC_REG && mask)
        native_rsp_set_pc(sp->regs2[reg]);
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
    do_SP_Task_at(sp, sp->mi->r4300->cp0.count_clock, 0);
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

    if ((pending & RSP_PENDING_IRQ_SET) ||
        ((sp->rsp_completion_status & SP_STATUS_BROKE) &&
         (sp->regs[SP_STATUS_REG] & SP_STATUS_INTR_BREAK)))
    {
        raise_rcp_interrupt(sp->mi, MI_INTR_SP);
    }
}

void rsp_end_of_dma_event(void* opaque)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    fifo_pop(sp);
}

void rsp_rebase_dma(struct rsp_core* sp)
{
    struct cp0* cp0 = &sp->mi->r4300->cp0;
    sp->dma_end_clock = cp0->count_clock;
    sp->dma_end_overhang = 0;
    sp->slice_start_clock = sp->slice_end_clock = cp0->count_clock;
    sp->slice_overhang = 0;
    for (struct node* e = cp0->q.first; e; e = e->next) {
        if (e->data.type == RSP_DMA_EVT) sp->dma_end_clock = e->data.deadline;
        if (e->data.type == SP_INT) sp->slice_end_clock = e->data.deadline;
    }
}

#include "headless.h"
#define CPU_JIT_REAL_RDRAM
#define main unused_legacy_timing_main
#include "../benchmarks/cpu_timing.c"
#undef main

void read_rdram_dram(void *opaque, uint32_t address, uint32_t *value)
{
    const struct rdram *ram = opaque;
    *value = ram->dram[rdram_dram_address(address)];
}

void write_rdram_dram(void *opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rdram *ram = opaque;
    masked_write(&ram->dram[rdram_dram_address(address)], value, mask);
}
static void fresh(unsigned accurate,unsigned phase)
{
    r4300_jit_destroy(&cpu);memset(&memory,0,sizeof(memory));memset(&mi,0,sizeof(mi));setup(0);
    cpu.cache_timing=accurate;cpu.compat_issue_clock=!accurate;cpu.cp0.regs[CP0_STATUS_REG]=CP0_STATUS_CU1|CP0_STATUS_FR;
    cpu.cp0.count_phase=phase;cpu.cp0.count_clock=1000;cpu.cp0.cycle_count=-100000;
    cpu.icache_fill_index=cpu.write_buffer_count=0;r4300_pipeline_reset(&cpu);
}

static void rcp_progress(void *opaque)
{
    unsigned *events = opaque;
    const unsigned tick = ++(*events);
    assert(cpu.cp0.count_clock == tick);
    assert(cpu.regs[1] == 2 * tick);
    assert(cpu.instruction_pc.addr == 0x80000000u + 8 * tick);
}

static void replace_instruction(void *opaque)
{
    rcp_progress(opaque);
    invalidate_r4300_cached_code(&cpu, 8, 4);
    code[2] = 0x24210007; /* ADDIU r1, r1, 7 */
}

static void signal_sp_irq(void *opaque)
{
    rcp_progress(opaque);
    raise_maskable_interrupt(&cpu, CP0_CAUSE_IP2);
}

static void check_jit_rcp_progress(void)
{
    unsigned events = 0;
    uint64_t stats[4];
    setup(1);
    cpu.cache_timing = 1;
    cpu.icache_tags[0] = 1;
    for (unsigned i = 0; i < 8; ++i) code[i] = 0x24210001; /* ADDIU r1, r1, 1 */
    const struct interrupt_handler progress = { .callback = rcp_progress, .opaque = &events };
    cpu.cp0.interrupt_handlers[6] = progress;
    cpu.cp0.interrupt_handlers[11] = progress;
    cpu.cp0.interrupt_handlers[13] = progress;
    cpu.cp0.interrupt_handlers[4].callback = stop_event;
    add_interrupt_event(&cpu.cp0, SP_INT, 1);
    add_interrupt_event(&cpu.cp0, RSP_DMA_EVT, 2);
    add_interrupt_event(&cpu.cp0, DP_DMA_EVT, 3);
    add_interrupt_event(&cpu.cp0, PI_INT, 4);
    r4300_jit_run(&cpu);
    assert(events == 3 && cpu.regs[1] == 8 && cpu.cp0.count_clock == 4);
    r4300_jit_stats(&cpu, stats);
    assert(stats[0] == 1); /* No separate compilation at each event boundary. */

    /* A DMA write to uncached instructions must still force a new lookup. */
    setup(1);
    events = 0;
    for (unsigned i = 0; i < 4; ++i) code[i] = 0x24210001;
    cpu.cp0.interrupt_handlers[11].callback = replace_instruction;
    cpu.cp0.interrupt_handlers[11].opaque = &events;
    cpu.cp0.interrupt_handlers[4].callback = stop_event;
    add_interrupt_event(&cpu.cp0, RSP_DMA_EVT, 1);
    add_interrupt_event(&cpu.cp0, PI_INT, 2);
    r4300_jit_run(&cpu);
    assert(events == 1 && cpu.regs[1] == 10 && cpu.cp0.count_clock == 2);

    /* An unmasked SP interrupt redirects execution to the exception vector. */
    setup(1);
    events = 0;
    cpu.cp0.regs[CP0_STATUS_REG] = CP0_STATUS_IE | CP0_CAUSE_IP2;
    for (unsigned i = 0; i < 4; ++i) code[i] = 0x24210001;
    code[0x180 / 4] = 0x24210007;
    cpu.cp0.interrupt_handlers[6].callback = signal_sp_irq;
    cpu.cp0.interrupt_handlers[6].opaque = &events;
    cpu.cp0.interrupt_handlers[4].callback = stop_event;
    add_interrupt_event(&cpu.cp0, SP_INT, 1);
    add_interrupt_event(&cpu.cp0, PI_INT, 2);
    r4300_jit_run(&cpu);
    assert(events == 1 && cpu.regs[1] == 9 && cpu.cp0.regs[CP0_EPC_REG] == 0x80000008u);
    assert(cpu.instruction_pc.addr == 0x80000188u);
}

static void check_scaled_jit(unsigned accurate, unsigned shift)
{
    uint64_t result[7];
    for (unsigned native = 0; native <= 1; ++native) {
        setup(native);
        cpu.cache_timing = accurate;
        cpu.compat_issue_clock = !accurate;
        cpu.cp0.overclock_shift = shift;
        cpu.cp0.count_phase = (2u << shift) - 1;
        cpu.cp0.interrupt_handlers[4].callback = stop_event;
        code[0] = 0x24210001; /* ADDIU r1, r1, 1 */
        code[1] = 0x24230007; /* ADDIU r3, r1, 7 */
        code[2] = 0x00032080; /* SLL r4, r3, 2 */
        code[3] = 0x40054800; /* MFC0 r5, COUNT */
        code[4] = 0x1000fffb; /* BEQ zero, zero, back to code[0] */
        code[5] = 0x24420001; /* ADDIU r2, r2, 1 in the delay slot */
        add_interrupt_event(&cpu.cp0, PI_INT, 109);
        if (native) r4300_jit_run(&cpu);
        else while (!breakloop) r4300_ops_execute_one(&cpu);
        const uint64_t observed[] = {cpu.regs[1], cpu.regs[2], cpu.regs[3], cpu.regs[4], cpu.regs[5],
            cpu.instruction_pc.addr, r4300_cpu_clock(&cpu)};
        assert(cpu.regs[1] > 1 && cpu.cp0.count_clock >= 109);
        if (!native) memcpy(result, observed, sizeof(result));
        else {
            assert(!memcmp(result, observed, sizeof(result)));
            uint64_t stats[2];
            r4300_jit_optimization_stats(&cpu, stats);
            assert(stats[0] > 0);
        }
    }
}

static void check_posted_writes(unsigned accurate, unsigned native)
{
    struct rdram ram = {0};
    setup(native);
    ram.dram = code;
    ram.dram_size = sizeof(code);
    memory.handlers[0] = (struct mem_handler){&ram, read_rdram_dram, write_rdram_dram};
    cpu.cache_timing = accurate;
    cpu.compat_issue_clock = !accurate;
    cpu.cp0.regs[CP0_CONFIG_REG] = 3;
    cpu.icache_tags[0] = 1;
    cpu.regs[1] = (int64_t)(int32_t)0xa0000200;
    cpu.regs[2] = UINT32_C(0x12345678);
    cpu.regs[3] = 0xab;
    code[0] = UINT32_C(0xac220000); /* SW r2, 0(r1) */
    code[1] = UINT32_C(0xa0230002); /* SB r3, 2(r1) */
    code[2] = UINT32_C(0x8c240000); /* LW r4, 0(r1) */

    cpu.execute_one(&cpu);
    assert(cpu.write_buffer_count == 1 && code[0x200 / 4] == 0);
    assert(get_event(&cpu.cp0.q, CPU_WRITE_EVT));
    cpu.execute_one(&cpu);
    assert(cpu.write_buffer_count == 2 && code[0x200 / 4] == 0);
    cpu.execute_one(&cpu);
    assert(cpu.regs[4] == UINT32_C(0x1234ab78) && code[0x200 / 4] == cpu.regs[4]);
    assert(!cpu.write_buffer_count && !get_event(&cpu.cp0.q, CPU_WRITE_EVT));
}

static void check_streaming_stores(unsigned native)
{
    struct rdram ram = {0};
    setup(native);
    ram.dram = code;
    ram.dram_size = sizeof(code);
    memory.handlers[0] = (struct mem_handler){&ram, read_rdram_dram, write_rdram_dram};
    cpu.cache_timing = 1;
    cpu.compat_issue_clock = 0;
    cpu.cp0.regs[CP0_CONFIG_REG] = 3;
    cpu.icache_tags[0] = 1;
    cpu.regs[1] = (int64_t)(int32_t)0xa0000200;
    cpu.regs[2] = 0x5678;
    code[0] = UINT32_C(0xac220000); /* SW r2, 0(r1) */
    code[1] = UINT32_C(0xac220004); /* SW r2, 4(r1) */
    code[2] = UINT32_C(0xac22000c); /* SW r2, 12(r1) */
    for (unsigned i = 0; i < 3; ++i) cpu.execute_one(&cpu);
    assert(cpu.write_buffer_count == 3);
    assert(cpu.write_buffer_end[1] - cpu.write_buffer_end[0] == 15);
    assert(cpu.write_buffer_end[2] - cpu.write_buffer_end[1] == 38);
    r4300_write_buffer_wait(&cpu);
    assert(code[128] == 0x5678 && code[129] == 0x5678 && code[131] == 0x5678);
}

static void check_instruction_store_order(void)
{
    const uint32_t va = 0x80000200, pa = 0x200;
    setup(0);
    cpu.cache_timing = 1;
    cpu.cp0.regs[CP0_CONFIG_REG] = 3;
    code[pa / 4] = 0x12345678;
    cpu.icache_tags[pa / 32] = 1;
    r4300_write_buffer_post(&cpu, 6, pa, UINT64_C(0xabcdef0100000000),
        UINT64_C(0xffffffff00000000));
    /* A resident instruction survives a pending uncached store. */
    assert(*fast_mem_access(&cpu, va) == 0x12345678);
    assert(cpu.write_buffer_count == 1 && code[pa / 4] == 0x12345678);
    r4300_cache_operation(&cpu, 0x14, va, pa);
    assert(!cpu.write_buffer_count && *fast_mem_access(&cpu, va) == 0xabcdef01);

    /* Prefetch sees older writes in order, without retiring them early. */
    r4300_cache_operation(&cpu, 0x10, va, pa);
    code[pa / 4 + 2] = 0x01020304;
    r4300_write_buffer_post(&cpu, 6, pa, UINT64_C(0x0011220033445566),
        UINT64_C(0x00ffff00ffffffff));
    r4300_write_buffer_post(&cpu, 6, pa, UINT64_C(0x0000770000000000),
        UINT64_C(0x0000ff0000000000));
    const uint64_t start = r4300_cpu_clock(&cpu);
    r4300_prefetch_access_cycles(&cpu, va);
    assert(*fast_mem_access(&cpu, va) == 0xab117701);
    assert(*fast_mem_access(&cpu, va + 4) == 0x33445566);
    assert(*fast_mem_access(&cpu, va + 8) == 0x01020304);
    assert(cpu.write_buffer_count == 2 && r4300_cpu_clock(&cpu) == start);
    assert(code[pa / 4] == 0xabcdef01 && code[pa / 4 + 1] == 0);
    r4300_write_buffer_wait(&cpu);
    assert(code[pa / 4] == 0xab117701 && code[pa / 4 + 1] == 0x33445566);
}

static void check_write_buffer_capacity(void)
{
    setup(0);
    uint64_t start = r4300_cpu_clock(&cpu);
    for (unsigned i = 0; i < 5; ++i) {
        r4300_write_buffer_post(&cpu, 6, 0x300 + 8 * i,
            ((uint64_t)(i + 1) << 32) | (i + 6), UINT64_MAX);
    }
    assert(r4300_cpu_clock(&cpu) == start + 6);
    assert(code[0x300 / 4] == 1 && code[0x304 / 4] == 6);
    assert(code[0x308 / 4] == 0 && cpu.write_buffer_count == 4);

    cp0_step_cycles(&cpu.cp0, 6);
    assert(cpu.cp0.cycle_count == 0);
    gen_interrupt(&cpu);
    assert(code[0x308 / 4] == 2 && code[0x30c / 4] == 7);
    assert(code[0x310 / 4] == 0 && cpu.write_buffer_count == 3);
    r4300_write_buffer_wait(&cpu);
    assert(r4300_cpu_clock(&cpu) == start + 30 && !cpu.write_buffer_count);
    assert(code[0x320 / 4] == 5 && code[0x324 / 4] == 10);
    assert(!get_event(&cpu.cp0.q, CPU_WRITE_EVT));
}

static void check_uncached_refresh(void)
{
    struct vi_controller vi = {0};
    struct rsp_core sp = {0};
    struct ri_controller ri = {0};
    sp.ri = &ri;
    vi.clock = 46875000;
    vi.regs[VI_H_SYNC_REG] = 999;
    ri.regs[RI_REFRESH_REG] = 0x60034;
    for (unsigned shift = 0; shift <= 2; ++shift) {
        fresh(1, 0);
        cpu.sp = &sp;
        cpu.vi = &vi; /* VI_STATUS is blank, horizontal sync continues. */
        cpu.cp0.overclock_shift = shift;
        uint64_t before = r4300_cpu_clock(&cpu);
        r4300_data_access_cycles_explicit(&cpu, 0xa0000100, 0x100, 0, 0);
        assert(r4300_cpu_clock(&cpu) - before == ((32u + 96) << shift));
        before = r4300_cpu_clock(&cpu);
        r4300_data_access_cycles_explicit(&cpu, 0xa0000100, 0x100, 0, 0);
        assert(r4300_cpu_clock(&cpu) - before == (31u << shift));
        cpu.sp = NULL;
        cpu.vi = NULL;
    }
}

static void check_uncached_grants(void)
{
    struct vi_controller vi = {0};
    fresh(1, 0);
    cpu.vi = &vi;
    uint64_t before = r4300_cpu_clock(&cpu);
    r4300_data_access_cycles_width(&cpu, 0xa0000000, 0, 0, 0, 8);
    assert(r4300_cpu_clock(&cpu) - before == 34);
    assert(r4300_icache_read_cycles(&cpu, 32) == 45);
    assert(r4300_icache_read_cycles(&cpu, 2048) == 51);
    assert(r4300_icache_read_cycles(&cpu, 0x100000) == 45);
    before = r4300_cpu_clock(&cpu);
    r4300_data_access_cycles_width(&cpu, 0xa0000008, 8, 0, 0, 8);
    assert(r4300_cpu_clock(&cpu) - before == 34);
    before = r4300_cpu_clock(&cpu);
    r4300_data_access_cycles_width(&cpu, 0xa0000800, 0x800, 0, 0, 8);
    assert(r4300_cpu_clock(&cpu) - before == 41);
    before = r4300_cpu_clock(&cpu);
    r4300_data_access_cycles_explicit(&cpu, 0xa0100000, 0x100000, 0, 0);
    assert(r4300_cpu_clock(&cpu) - before == 32);
    struct rsp_core sp = {0};
    struct rdp_core dp = {0};
    struct ri_controller ri = {0};
    cpu.sp = &sp;
    sp.dp = &dp;
    sp.ri = &ri;
    dp.timing.cycle_type = 3;
    dp.timing.deadline = cpu.cp0.count_clock + 20;
    before = r4300_cpu_clock(&cpu);
    r4300_data_access_cycles_explicit(&cpu, 0xa0100010, 0x100010, 0, 0);
    assert(r4300_cpu_clock(&cpu) - before == 51);
    before = r4300_cpu_clock(&cpu);
    r4300_data_access_cycles_explicit(&cpu, 0xa0100020, 0x100020, 0, 0);
    assert(r4300_cpu_clock(&cpu) - before == 31);
    /* Horizontal refresh continues while scanout is disabled. */
    vi.clock = 46875000;
    vi.regs[VI_H_SYNC_REG] = 1023;
    cpu.cp0.count_clock = 2048;
    assert(!r4300_refresh_wait(&cpu, 0));
    ri.regs[RI_REFRESH_REG] = 0x60034;
    assert(r4300_refresh_wait(&cpu, 0) > r4300_refresh_wait(&cpu, 1));
    cpu.cp0.count_clock += 128;
    assert(!r4300_refresh_wait(&cpu, 0));
    cpu.sp = NULL;
    cpu.vi = NULL;
}

static void check_dirty_victim(void)
{
    static uint32_t words[4096];
    struct rdram ram = {0};
    setup(0);
    ram.dram = words;
    ram.dram_size = sizeof(words);
    memory.handlers[0] = (struct mem_handler){&ram, read_rdram_dram, write_rdram_dram};
    cpu.cache_timing = 1;
    cpu.dcache_tags[0] = 3;
    for (unsigned i = 0; i < 4; ++i) {
        cpu.dcache_words[0][i] = 0x20 + i;
        words[0x2000 / 4 + i] = 0x40 + i;
    }
    uint64_t start = r4300_cpu_clock(&cpu);
    assert(r4300_data_access_cycles_explicit(&cpu, 0x80002000, 0x2000, 0, 1));
    assert(r4300_cpu_clock(&cpu) == start + R4300_DCACHE_FILL_CYCLES);
    assert(cpu.dcache_words[0][0] == 0x40 && words[0] == 0);
    assert(cpu.write_buffer_count == 2);
    r4300_write_buffer_wait(&cpu);
    /* A posted dirty victim overlaps the last three clocks of the fill. */
    assert(r4300_cpu_clock(&cpu) == start + R4300_DCACHE_FILL_CYCLES + 37);
    for (unsigned i = 0; i < 4; ++i) assert(words[i] == 0x20 + i);

    /* Only consecutive writebacks to the same row share setup. */
    cpu.dcache_refill_end = 0;
    for (unsigned i = 62; i <= 64; ++i) {
        cpu.dcache_tags[i] = 3;
        start = r4300_cpu_clock(&cpu);
        r4300_dcache_writeback(&cpu, 0x80000000 + 16 * i);
        assert(r4300_cpu_clock(&cpu) == start + R4300_DCACHE_WRITEBACK_CYCLES - (i == 63 ? 6 : 0));
    }
}

int main(void)
{
    unit_headless();unsigned cases=0;
    check_jit_rcp_progress();
    ++cases;
    for (unsigned accurate = 0; accurate <= 1; ++accurate)
        for (unsigned native = 0; native <= 1; ++native) {
            check_posted_writes(accurate, native);
            ++cases;
        }
    for (unsigned native = 0; native <= 1; ++native) {
        check_streaming_stores(native);
        ++cases;
    }
    check_instruction_store_order();
    ++cases;
    check_write_buffer_capacity();
    ++cases;
    check_dirty_victim();
    ++cases;
    check_uncached_refresh();
    check_uncached_grants();
    for (unsigned phase = 0; phase < 2; ++phase) {
        fresh(1, phase);
        cpu.cp0.regs[CP0_COUNT_REG] = UINT32_MAX - 40;
        add_interrupt_event(&cpu.cp0, SI_INT, 100);
        uint64_t before = r4300_cpu_clock(&cpu);
        r4300_data_access_cycles_explicit(&cpu, 0xbfc007c0, 0x1fc007c0, 0, 0);
        assert(r4300_cpu_clock(&cpu) - before == 200 - phase + 1974 * 3 / 2);
    }
    ++cases;
    const struct {uint32_t op;unsigned clocks;} ops[]={
        {0,1},{0x00220018,5},{0x0022001a,37},{0x0022001c,8},{0x0022001e,69},
        /* CACHE operations on invalid lines, without any bus transfers. */
        {0xbc800000,6},{0xbc810000,5},{0xbc840000,7},{0xbc850000,6},
        {0xbc880000,7},{0xbc890000,6},{0xbc8d0000,7},{0xbc900000,6},
        {0xbc910000,5},{0xbc950000,5},{0xbc980000,6},{0xbc990000,5},
        {0x40816000,2},{0x44810000,1},{0x460208c0,3},{0x460208c2,5},
        {0x462208c2,8},{0x460208c3,29},{0x462208c3,58},{0x460008c4,29},{0x462008c4,58}
    };
    for(unsigned accurate=0;accurate<2;++accurate)for(unsigned phase=0;phase<2;++phase)
    for(unsigned i=0;i<sizeof(ops)/sizeof(ops[0]);++i){
        fresh(accurate,phase);cpu.regs[1]=9;cpu.regs[2]=3;
        cpu.regs[4]=(int64_t)(int32_t)0x80000200;
        if(ops[i].op==0x40816000)cpu.regs[1]=cpu.cp0.regs[CP0_STATUS_REG];
        if(((ops[i].op>>21)&31)==17){cpu.cp1.regs[1].float64=4.25;cpu.cp1.regs[2].float64=2.25;}
        else{cpu.cp1.regs[1].float32[0]=4.25;cpu.cp1.regs[2].float32[0]=2.25;}
        /* Supply a fetched opcode so the assertion isolates issue/execute
         * latency; the existing cache suite covers fetch and bus timing. */
        cpu.prefetch_pc=cpu.instruction_pc.addr;cpu.prefetch_op=ops[i].op;cpu.prefetch_valid=1;
        uint64_t before=r4300_cpu_clock(&cpu);r4300_ops_execute_one(&cpu);
        unsigned expected=ops[i].clocks+!accurate;
        if(r4300_cpu_clock(&cpu)-before!=expected)fprintf(stderr,"Timing op=%08x accurate=%u phase=%u got=%llu expected=%u\n",ops[i].op,accurate,phase,(unsigned long long)(r4300_cpu_clock(&cpu)-before),expected);
        assert(r4300_cpu_clock(&cpu)-before==expected);++cases;
    }
    /* Cached Compatible must share issue and D-cache-hit clocks, and retain
     * operand-dependent FPU shortcuts, at either COUNT half-clock phase. */
    for(unsigned phase=0;phase<2;++phase) {
        fresh(1,phase);cpu.compat_issue_clock=1;
        cpu.prefetch_pc=cpu.instruction_pc.addr;cpu.prefetch_op=0;cpu.prefetch_valid=1;
        uint64_t before=r4300_cpu_clock(&cpu);r4300_ops_execute_one(&cpu);
        assert(r4300_cpu_clock(&cpu)-before==1);++cases;
        fresh(1,phase);cpu.compat_issue_clock=1;
        cpu.regs[2]=(int64_t)(int32_t)0x80000000;
        cpu.dcache_tags[0]=1;cpu.dcache_words[0][0]=123;
        before=r4300_cpu_clock(&cpu);
        const uint32_t hit_ops[]={0x8c430000,0x24840001};
        for(unsigned i=0;i<2;++i) {
            cpu.prefetch_pc=cpu.instruction_pc.addr;cpu.prefetch_op=hit_ops[i];cpu.prefetch_valid=1;
            r4300_ops_execute_one(&cpu);
        }
        assert(r4300_cpu_clock(&cpu)-before==2 && cpu.regs[3]==123);++cases;
        fresh(1,phase);cpu.compat_issue_clock=1;
        cpu.cp1.regs[1].float32[0]=1;cpu.cp1.regs[2].float32[0]=2.25f;
        cpu.prefetch_pc=cpu.instruction_pc.addr;cpu.prefetch_op=0x460208c2;cpu.prefetch_valid=1;
        before=r4300_cpu_clock(&cpu);r4300_ops_execute_one(&cpu);
        assert(r4300_cpu_clock(&cpu)-before==2 && cpu.cp1.regs[3].float32[0]==2.25f);++cases;
    }
    const unsigned steps[]={1,2,3,16,69,1000,1048576};
    for(unsigned phase=0;phase<2;++phase)for(unsigned wrap=0;wrap<2;++wrap){
        fresh(0,phase);uint32_t start=wrap?UINT32_MAX-4:10;cpu.cp0.regs[CP0_COUNT_REG]=start;
        uint64_t total=phase;
        for(unsigned i=0;i<7;++i){cp0_step_cycles(&cpu.cp0,steps[i]);total+=steps[i];
            assert(cpu.cp0.regs[CP0_COUNT_REG]==(uint32_t)(start+total/2));
            assert(cpu.cp0.count_clock==1000+(int64_t)(total/2) && cpu.cp0.count_phase==(total&1));++cases;}
    }
    for(unsigned accurate=0;accurate<2;++accurate)for(unsigned write=0;write<2;++write){
        fresh(accurate,1);uint64_t before=r4300_cpu_clock(&cpu);
        r4300_data_access_cycles_explicit(&cpu,0xa4040010,0x04040010,write,0);
        assert(r4300_cpu_clock(&cpu)-before==(write?8:21));++cases;
    }
    for (unsigned shift = 1; shift <= 2; ++shift) {
        unsigned divider = 2u << shift;
        for (unsigned accurate = 0; accurate <= 1; ++accurate) {
            fresh(accurate, divider - 1);
            cpu.cp0.overclock_shift = shift;
            cpu.cp0.regs[CP0_COUNT_REG] = UINT32_MAX;
            cpu.cp0.cycle_count = -2;
            uint64_t before = r4300_cpu_clock(&cpu);
            assert(cp0_cycles_before_event(&cpu.cp0) == divider);
            cp0_step_cycles(&cpu.cp0, 1);
            assert(cpu.cp0.count_phase == 0 && cpu.cp0.regs[CP0_COUNT_REG] == 0);
            assert(cpu.cp0.count_clock == 1001 && cpu.cp0.cycle_count == -1);
            assert(r4300_cpu_clock(&cpu) == before + 1);
            r4300_data_access_cycles_explicit(&cpu, 0xa4040010, 0x04040010, 1, 0);
            assert(cpu.cp0.count_phase == 0 && cpu.cp0.count_clock == 1005);
            assert(r4300_cpu_clock(&cpu) == before + 1 + 8 * (1u << shift));
            if (accurate) {
                cpu.count_write_clock = r4300_cpu_clock(&cpu);
                cpu.count_write_value = 123;
                cpu.count_write_valid = 1;
                cpu.cp0.regs[CP0_COUNT_REG] = 122;
                cp0_step_cycles(&cpu.cp0, divider - 1);
                assert(r4300_read_count(&cpu) == 123);
                cp0_step_cycles(&cpu.cp0, 1);
                assert(r4300_read_count(&cpu) == 123);
            }
            ++cases;
        }
        check_scaled_jit(0, shift);
        check_scaled_jit(1, shift);
        cases += 2;
    }
    for(unsigned phase=0;phase<2;++phase)for(unsigned cached=0;cached<2;++cached)
    for(unsigned write=0;write<2;++write){
        fresh(0,phase);uint64_t before=r4300_cpu_clock(&cpu);
        r4300_data_access_cycles_explicit(&cpu,cached?0x80000100:0xa0000100,0x100,write,cached);
        assert(r4300_cpu_clock(&cpu)-before==7);++cases;
    }
    for(unsigned accurate=0;accurate<2;++accurate)for(unsigned phase=0;phase<2;++phase){
        fresh(accurate,phase);cpu.cp1.regs[1].float32[0]=1;cpu.cp1.regs[2].float32[0]=2.25f;
        cpu.prefetch_pc=cpu.instruction_pc.addr;cpu.prefetch_op=0x460208c2;cpu.prefetch_valid=1;
        uint64_t before=r4300_cpu_clock(&cpu);r4300_ops_execute_one(&cpu);
        assert(r4300_cpu_clock(&cpu)-before==2+!accurate);
        assert(cpu.cp1.regs[3].float32[0]==2.25f && !cpu.cp1.fcr31);++cases;
    }
    fresh(1,0);assert(r4300_pipeline_cycles(&cpu,0x8c220000)==0);
    assert(r4300_pipeline_cycles(&cpu,0x00441821)==1);assert(r4300_pipeline_cycles(&cpu,0)==0);
    assert(r4300_pipeline_cycles(&cpu,0x00441821)==0);++cases;
    r4300_pipeline_reset(&cpu);assert(r4300_pipeline_cycles(&cpu,0x46041180)==0);
    assert(r4300_pipeline_cycles(&cpu,0x46083280)==1);++cases;
    r4300_pipeline_reset(&cpu);assert(r4300_pipeline_cycles(&cpu,0x46041032)==0);
    assert(r4300_pipeline_cycles(&cpu,0x45010000)==0);++cases;
    r4300_pipeline_reset(&cpu);assert(r4300_pipeline_cycles(&cpu,0x46041182)==0);
    assert(r4300_pipeline_cycles(&cpu,0xe4060000)==1);++cases;
    r4300_pipeline_reset(&cpu);assert(r4300_pipeline_cycles(&cpu,0x46041182)==0);
    assert(r4300_pipeline_cycles(&cpu,0xe4070000)==0);++cases;
    fresh(0,0);cpu.pipeline_load_mask=2;cpu.pipeline_fpu_result_mask=4;cpu.pipeline_fpu_cc=cpu.pipeline_cached_store=1;
    r4300_begin_prefetched_instruction_cycles(&cpu,0,0x80000000,1,0);
    assert(!cpu.pipeline_load_mask && !cpu.pipeline_fpu_result_mask && !cpu.pipeline_fpu_cc && !cpu.pipeline_cached_store);++cases;
    /* Fill pressure follows the monotonic scheduler clock, not writable or
     * wrapping CP0 COUNT. Keep the native admission bound conservative. */
    assert(R4300_ICACHE_FILL_IDLE_CYCLES <= R4300_ICACHE_FILL_CYCLES);
    assert(R4300_ICACHE_FILL_BUSY_CYCLES <= R4300_ICACHE_FILL_CYCLES);
    struct vi_controller fill_vi={0};struct rdp_core fill_dp={0};
    for(unsigned wrap=0;wrap<2;++wrap)for(unsigned phase=0;phase<2;++phase){
        fresh(1,phase);cpu.cp0.count_clock=wrap?INT64_C(0x100000000)+1000:1000;
        cpu.cp0.regs[CP0_COUNT_REG]=UINT32_MAX-1;cpu.vi=&fill_vi;fill_vi.dp=&fill_dp;
        fill_dp.timing.deadline=cpu.cp0.count_clock;
        assert(r4300_icache_fill_cycles(&cpu)==R4300_ICACHE_FILL_IDLE_CYCLES);++cases;
        fill_dp.timing.deadline=cpu.cp0.count_clock+1;
        assert(r4300_icache_fill_cycles(&cpu)==R4300_ICACHE_FILL_BUSY_CYCLES);++cases;
        fill_dp.timing.cycle_type=3;
        assert(r4300_icache_fill_cycles(&cpu)==R4300_ICACHE_FILL_RECT_CYCLES);++cases;
        fill_dp.timing.cycle_type=0;
        fill_vi.dp=NULL;
        assert(r4300_icache_fill_cycles(&cpu)==R4300_ICACHE_FILL_IDLE_CYCLES);++cases;
    }
    r4300_jit_destroy(&cpu);printf("Timing: %u On/Off latency, half-clock, wrap, RCP and pipeline contracts passed.\n",cases);return 0;
}

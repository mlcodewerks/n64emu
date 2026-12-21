/* Run native/precise memory, branch and event-boundary vectors in the
 * simplified timing profiles. Reuse the Accurate differential harness. */
#include "device/r4300/memory_timing.h"

static unsigned off_profile = 1;
static const unsigned ram_profiles[] = {R4300_RAM_DEFAULT, R4300_RAM_COMPATIBLE, R4300_RAM_IDLE};
#define CPU_CACHE_CHECKS_OFF_PROFILE off_profile
#define CPU_CACHE_CHECKS_RAM_PROFILE (ram_profiles[off_profile - 1])
#define CPU_CACHE_CHECKS_MAIN profile_checks_main
#include "../benchmarks/accurate-perf/cpu_cache_checks.c"
#if defined(__x86_64__) || defined(_M_X64)
static unsigned exits;
static int store_exit(struct r4300_core *r, void *block, unsigned index, unsigned phase)
{
    (void)r; (void)block; (void)index; (void)phase;
    ++exits;
    return 0;
}

/* Reuse one compiled block across VI changes. A tight event deadline must
 * admit the idle run but force precise execution for the longer allowance. */
static void live_ram_checks(void)
{
    struct n64emujit *jit = n64emujit_create();
    verify(jit != NULL, "live RAM JIT", 0, 0);
    const uint32_t ops[] = {0xac220000, 0x8c230000}; /* SW v0,0(at); LW v1,0(at) */
    struct n64emujit_config c = {0};
    c.virtual_pc = 0x80000000;
    c.compat_issue_clock = 1;
    c.commits = &cpu.retired_ops;
    for (unsigned build = R4300_RAM_COMPATIBLE; build <= R4300_RAM_IDLE; ++build) {
        c.fast_memory_timing = build;
        n64emujit_entry fn = n64emujit_compile_optimized(jit, NULL, ops, 2, store_exit, &c);
        verify(fn != NULL, "live RAM compile", build, 0);
        for (unsigned n = 0; n < 4; ++n) {
            memory_initial(0, 0);
            cpu.fast_memory_timing = n & 1 ? R4300_RAM_IDLE : R4300_RAM_COMPATIBLE;
            cpu.cp0.cycle_count = n < 2 ? -10 : -3;
            cpu.regs[2] = 12345;
            backing[0x10000 / 4] = exits = 0;
            fn(&cpu);
            unsigned ticks = 2 + r4300_off_ram_cycles(cpu.fast_memory_timing);
            if (n == 2)
                verify(exits == 1 && !backing[0x10000 / 4] && !cpu.retired_ops,
                       "live RAM event exit", build, n);
            else
                verify(!exits && cpu.regs[3] == 12345 && cpu.retired_ops == 2 &&
                       cpu.cp0.count_clock == 1000 + ticks, "live RAM charge", build, n);
        }
    }
    n64emujit_destroy(jit);
}

static void mapped_store_checks(void)
{
    struct n64emujit *jit = n64emujit_create();
    verify(jit != NULL, "mapped store JIT", 0, 0);
    const uint32_t op = 0xac220000; /* sw v0,0(at) */
    struct n64emujit_config c = {0};
    c.virtual_pc = 0x80000000;
    c.compat_issue_clock = off_profile;
    c.fast_memory_timing = CPU_CACHE_CHECKS_RAM_PROFILE;
    c.commits = &cpu.retired_ops;
    n64emujit_entry fn = n64emujit_compile_optimized(jit, NULL, &op, 1, store_exit, &c);
    verify(fn != NULL, "mapped store compile", 0, 0);
    for (unsigned mode = 0; mode < 3; ++mode) {
        memory_initial(0, 0);
        cpu.regs[1] = 0x40000000;
        cpu.regs[2] = 0x76543210;
        struct tlb_entry *e = &cpu.cp0.tlb.entries[0];
        e->start_even = 0x40000000;
        e->end_even = 0x40000fff;
        e->g = e->v_even = 1;
        e->d_even = mode != 2;
        e->c_even = mode == 1 ? 2 : 3;
        cpu.cp0.tlb.LUT_w[0x40000] = e->d_even ? 0x80010000 : 0;
        backing[0x10000 / 4] = exits = 0;
        fn(&cpu);
        verify(exits == (mode != 0) && backing[0x10000 / 4] == (mode ? 0 : 0x76543210),
               "mapped store permission and cache mode", 0, mode);
    }
    n64emujit_destroy(jit);
}
#endif
int main(void)
{
#if defined(__x86_64__) || defined(_M_X64)
    mapped_store_checks();
    live_ram_checks();
#endif
    for (off_profile = 1; off_profile <= sizeof(ram_profiles) / sizeof(ram_profiles[0]); ++off_profile)
        if (profile_checks_main()) return 1;
    return 0;
}

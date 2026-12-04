/* Run native/precise memory, branch and event-boundary vectors in the
 * simplified timing profiles. Reuse the Accurate differential harness. */
#include "device/r4300/memory_timing.h"

static unsigned off_profile = 1;
static const unsigned ram_profiles[] = {R4300_RAM_DEFAULT, R4300_RAM_COMPATIBLE, R4300_RAM_IDLE};
#define CPU_CACHE_CHECKS_OFF_PROFILE off_profile
#define CPU_CACHE_CHECKS_RAM_PROFILE (ram_profiles[off_profile - 1])
#define CPU_CACHE_CHECKS_MAIN profile_checks_main
#include "../benchmarks/accurate-perf/cpu_cache_checks.c"
int main(void)
{
    for (off_profile = 1; off_profile <= sizeof(ram_profiles) / sizeof(ram_profiles[0]); ++off_profile)
        if (profile_checks_main()) return 1;
    return 0;
}

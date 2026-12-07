#include "renderer_options.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static unsigned version, registered, timing_queries;
static const char *obsolete_timing;
static const char *cycle_timing;
static const char *cpu_overclock;
static const char *rdp_scale;
static const char *compatibility_hack;
static unsigned timing_registered;
static const char *overscan;
static unsigned crop_registered;
#ifndef N64EMU_USF
unsigned performance_cores_count(void) { return 4; }
#endif
static bool environment(unsigned command, void *data)
{
    switch (command) {
    case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
        *(unsigned *)data = version; return true;
    case RETRO_ENVIRONMENT_SET_VARIABLES: {
        const struct retro_variable *v = data;
        for (; v->key; ++v) {
            assert(strcmp(v->key, "wtfn64_timing")); ++registered;
            if (!strcmp(v->key, "n64emu_cycle_timing")) {
                assert(strstr(v->value, "; on|off")); ++timing_registered;
                assert(strstr(v->value,"|fast")==NULL);
            }
            if (!strcmp(v->key, "n64emu_cpu_overclock"))
                assert(strstr(v->value, "(restart required); 1x|2x|4x"));
            if (!strcmp(v->key, "wtfn64_crop_overscan")) {
                assert(!strcmp(v->value, "Crop overscan; enabled|disabled"));
                ++crop_registered;
            }
        }
        return true;
    }
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS: {
        const struct retro_core_option_definition *d = data;
        for (; d->key; ++d) {
            assert(strcmp(d->key, "wtfn64_timing")); ++registered;
            if (!strcmp(d->key, "n64emu_cycle_timing")) {
                assert(!strcmp(d->default_value, "on")); ++timing_registered;
                assert(!strcmp(d->desc, "Cycle Timing"));
                assert(!strcmp(d->values[0].value, "on") && !strcmp(d->values[0].label, "Enabled"));
                assert(!strcmp(d->values[1].value, "off") && !strcmp(d->values[1].label, "Disabled"));
                assert(d->values[2].value==NULL);
            }
            if (!strcmp(d->key, "n64emu_cpu_overclock"))
                assert(!strcmp(d->default_value, "1x") && !strcmp(d->values[2].value, "4x"));
            if (!strcmp(d->key, "wtfn64_crop_overscan")) {
                assert(!strcmp(d->default_value, "enabled"));
                ++crop_registered;
            }
        }
        return true;
    }
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2: {
        const struct retro_core_options_v2 *v2 = data;
#ifdef N64EMU_USF
        assert(!v2->categories);
#else
        assert(v2->categories && !strcmp(v2->categories[0].key, "hacks"));
        assert(!strcmp(v2->categories[0].desc, "Hacks"));
        assert(!strcmp(v2->categories[1].key, "arcade") && !v2->categories[2].key);
#endif
        const struct retro_core_option_v2_definition *d = v2->definitions;
        for (; d->key; ++d) {
            assert(strcmp(d->key, "wtfn64_timing"));
            if (!strcmp(d->key, "n64emu_cycle_timing")) {
                assert(!strcmp(d->default_value, "on")); ++timing_registered;
                assert(!strcmp(d->desc, "Cycle Timing"));
                assert(!strcmp(d->values[0].value, "on") && !strcmp(d->values[0].label, "Enabled"));
                assert(!strcmp(d->values[1].value, "off") && !strcmp(d->values[1].label, "Disabled"));
                assert(d->values[2].value==NULL);
                assert(d->category_key == NULL);
            } else if (!strcmp(d->key, "n64emu_cpu_overclock")) {
                assert(!strcmp(d->default_value, "1x") && !strcmp(d->values[1].value, "2x"));
                assert(d->category_key && !strcmp(d->category_key, "hacks"));
            } else if (!strcmp(d->key, "n64emu_ignore_tlb_exceptions") ||
                       !strcmp(d->key, "n64emu_disable_expansion_pak")) {
                assert(d->category_key && !strcmp(d->category_key, "hacks"));
                assert(!strcmp(d->default_value, "disabled") && !strcmp(d->values[1].value, "enabled"));
            } else if (!strcmp(d->key, "n64emu_rdp_scale")) {
                assert(d->category_key && !strcmp(d->category_key, "hacks"));
            } else if (!strncmp(d->key, "n64emu_aleck64_", sizeof("n64emu_aleck64_") - 1)) {
                assert(d->category_key && !strcmp(d->category_key, "arcade"));
            } else assert(!d->category_key);
            ++registered;
            if (!strcmp(d->key, "wtfn64_crop_overscan")) {
                assert(!strcmp(d->default_value, "enabled"));
                ++crop_registered;
            }
        }
        return false; /* Lack of category support must not lose registration. */
    }
    case RETRO_ENVIRONMENT_GET_VARIABLE: {
        struct retro_variable *v = data;
        if (!strcmp(v->key, "n64emu_cycle_timing")) {
            v->value = cycle_timing; return cycle_timing != NULL;
        }
        if (!strcmp(v->key, "n64emu_cpu_overclock")) {
            v->value = cpu_overclock; return cpu_overclock != NULL;
        }
        if (!strcmp(v->key, "n64emu_rdp_scale")) {
            v->value = rdp_scale; return rdp_scale != NULL;
        }
        if (!strcmp(v->key, "n64emu_ignore_tlb_exceptions") ||
            !strcmp(v->key, "n64emu_disable_expansion_pak")) {
            v->value = compatibility_hack; return compatibility_hack != NULL;
        }
        if (!strcmp(v->key, "wtfn64_crop_overscan")) {
            v->value = overscan; return overscan != NULL;
        }
        if (!strcmp(v->key, "wtfn64_timing")) {
            ++timing_queries; v->value = obsolete_timing; return obsolete_timing != NULL;
        }
        v->value = NULL; return false;
    }
    default: return false;
    }
}
int main(void)
{
    const char *old_values[] = {NULL, "off", "compatible", "fast", "on", "accurate"};
    for (version = 0; version <= 2; ++version) {
        registered = 0;
        crop_registered = 0;
        timing_registered = 0;
        renderer_register_options(environment);
#ifdef N64EMU_USF
        assert(registered == 9 && timing_registered == 0);
#else
        assert(registered == 28 && timing_registered == 1);
#endif
        assert(crop_registered == 1);
        for (unsigned i = 0; i < sizeof(old_values)/sizeof(old_values[0]); ++i) {
            obsolete_timing = old_values[i];
            renderer_read_options(environment);
#ifdef N64EMU_USF
            assert(!renderer_settings.per_cycle_timing && !renderer_settings.component_timing);
#else
            assert(renderer_settings.per_cycle_timing && renderer_settings.component_timing);
#endif
        }
    }
    assert(timing_queries == 0);
    const char *scales[] = {NULL, "1x", "2x", "4x", "3x"};
    for (unsigned i = 0; i < sizeof(scales) / sizeof(scales[0]); ++i) {
        rdp_scale = scales[i];
        renderer_read_options(environment);
#ifdef N64EMU_USF
        unsigned expected = 1;
#else
        unsigned expected = i == 2 ? 2 : i == 3 ? 4 : 1;
#endif
        assert(renderer_settings.upscale == expected);
        rdp_scale = "1x";
        renderer_read_live_options(environment);
        assert(renderer_settings.upscale == expected);
    }
    const char *clock_values[] = {"1x", "2x", "4x", NULL, "invalid"};
    for (unsigned i = 0; i < sizeof(clock_values) / sizeof(clock_values[0]); ++i) {
        cpu_overclock = clock_values[i];
        renderer_read_options(environment);
#ifdef N64EMU_USF
        unsigned shift = 0;
#else
        unsigned shift = i < 3 ? i : 0;
#endif
        assert(renderer_settings.cpu_overclock_shift == shift);
        cpu_overclock = "1x";
        renderer_read_live_options(environment);
        assert(renderer_settings.cpu_overclock_shift == shift);
    }
    compatibility_hack = "enabled";
    renderer_read_options(environment);
#ifdef N64EMU_USF
    assert(!renderer_settings.ignore_tlb_exceptions && !renderer_settings.disable_expansion_pak);
#else
    compatibility_hack = "disabled";
    renderer_read_live_options(environment);
    assert(renderer_settings.ignore_tlb_exceptions && renderer_settings.disable_expansion_pak);
#endif
    compatibility_hack = NULL;
    renderer_read_options(environment);
    assert(!renderer_settings.ignore_tlb_exceptions && !renderer_settings.disable_expansion_pak);
    const char *timing_values[] = {NULL, "off", "on", "fast", "invalid"};
    for (unsigned i = 0; i < sizeof(timing_values)/sizeof(timing_values[0]); ++i) {
        cycle_timing = timing_values[i];
        renderer_read_options(environment);
#ifdef N64EMU_USF
        assert(!renderer_settings.per_cycle_timing && !renderer_settings.component_timing);
        assert(!renderer_settings.relaxed_fp_status);
#else
        bool accurate = !cycle_timing || strcmp(cycle_timing, "off");
        bool fixed = N64EMU_RELAXED_FP_STATUS_AVAILABLE && !accurate;
        assert(renderer_settings.per_cycle_timing == accurate && renderer_component_timing());
        assert(renderer_settings.relaxed_fp_status == fixed);
        cycle_timing = accurate ? "off" : "on";
        renderer_read_live_options(environment);
        assert(renderer_settings.per_cycle_timing == accurate && renderer_component_timing());
        assert(renderer_settings.relaxed_fp_status == fixed);
#endif
    }
    const char *crop_values[] = {"enabled", "disabled", "enabled", NULL, "invalid"};
    for (unsigned i = 0; i < sizeof(crop_values) / sizeof(crop_values[0]); ++i) {
        overscan = crop_values[i];
        renderer_read_options(environment);
        assert(renderer_settings.overscan == (overscan && !strcmp(overscan, "enabled")));
        overscan = "disabled";
        renderer_read_live_options(environment);
        assert(!renderer_settings.overscan);
        overscan = "enabled";
        renderer_read_live_options(environment);
        assert(renderer_settings.overscan);
    }
    puts("Crop overscan: legacy/v1/v2 registration, startup and live toggles passed.");
    puts("Legacy and categorized options and game/USF timing policy passed, including obsolete saved settings.");
    return 0;
}

/* SoftRDP-only options, timing modes and live VI regression checks. */
#include "../src/renderer_options.h"
#include "../src/device/rcp/rdp/performance_cores.h"
#include "../src/device/rcp/rdp/softrdp/upstream/core/sr.h"
#include "../src/device/rcp/rdp/softrdp/upstream/core/sr_threads.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
retro_log_printf_t log_cb;
bool softrdp_native_lod = true;
static unsigned option_version, retired_queries;
static const char *timing, *filter, *dedither, *divot, *overscan, *bob;
static bool saw_timing_default;
static int retired(const char *key)
{
    return strstr(key,"glrdp") || strstr(key,"legacy") || strstr(key,"parallel") ||
        strstr(key,"ss_") || !strcmp(key,"wtfn64_renderer") ||
        !strcmp(key,"wtfn64_angrylion_upscale") || !strcmp(key,"wtfn64_native_lod") ||
        !strcmp(key,"wtfn64_angrylion_threads") ||
        !strcmp(key,"wtfn64_hle") || !strcmp(key,"wtfn64_rsp_hle") || !strcmp(key,"wtfn64_performance_cores") || !strcmp(key,"wtfn64_off_timing") || !strcmp(key,"wtfn64_native_tex_rect") || !strcmp(key,"wtfn64_timing");
}
static void check_default(const char *key,const char *value)
{
    CHECK(!retired(key));
    if (!strcmp(key,"n64emu_cycle_timing")) { CHECK(!strcmp(value,"on")); saw_timing_default=true; }
}
static void check_switch(const char *key,const char *desc,const struct retro_core_option_value *values)
{
    if (!strcmp(key,"n64emu_cycle_timing")) {
        CHECK(!strcmp(desc,"Cycle Timing"));
        CHECK(!strcmp(values[0].value,"on") && !strcmp(values[0].label,"Enabled"));
        CHECK(!strcmp(values[1].value,"off") && !strcmp(values[1].label,"Disabled"));
        CHECK(values[2].value==NULL);
    }
}
static bool environment(unsigned command,void *data)
{
    if (command==RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION) { *(unsigned*)data=option_version; return true; }
    if (command==RETRO_ENVIRONMENT_SET_VARIABLES) {
        for (const struct retro_variable *v=data;v->key;++v) {
            if (!strcmp(v->key,"n64emu_cycle_timing")) CHECK(strstr(v->value,"; on|off"));
            const char *first=strchr(v->value,';')+2;
            char value[64];size_t n=strcspn(first,"|");
            CHECK(n<sizeof(value));memcpy(value,first,n);value[n]=0;check_default(v->key,value);
        }
        return true;
    }
    if (command==RETRO_ENVIRONMENT_SET_CORE_OPTIONS) {
        for (const struct retro_core_option_definition *d=data;d->key;++d) { check_default(d->key,d->default_value);check_switch(d->key,d->desc,d->values); }
        return true;
    }
    if (command==RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2) {
        const struct retro_core_options_v2 *o=data;
        for (const struct retro_core_option_v2_definition *d=o->definitions;d->key;++d) { check_default(d->key,d->default_value);check_switch(d->key,d->desc,d->values); }
        return true;
    }
    if (command==RETRO_ENVIRONMENT_GET_VARIABLE) {
        struct retro_variable *v=data;
        if (retired(v->key)) { ++retired_queries;v->value="disabled";return true; }
        if (!strcmp(v->key,"n64emu_cycle_timing")) v->value=timing;
        else if (!strcmp(v->key,"wtfn64_vi_filter")) v->value=filter;
        else if (!strcmp(v->key,"wtfn64_vi_dedither")) v->value=dedither;
        else if (!strcmp(v->key,"wtfn64_vi_blur")) v->value=divot;
        else if (!strcmp(v->key,"wtfn64_crop_overscan")) v->value=overscan;
        else if (!strcmp(v->key,"wtfn64_angrylion_deinterlace")) v->value=bob;
        else return false;
        return v->value!=NULL;
    }
    return false;
}
static void check_options(void)
{
    for (option_version=0;option_version<=2;++option_version) {
        saw_timing_default=false;
        renderer_register_options(environment);
        CHECK(saw_timing_default);
    }
    renderer_read_options(environment);
    CHECK(renderer_settings.per_cycle_timing);
    unsigned cores=performance_cores_count();
    unsigned workers=cores>6?6:cores?cores:1;
    CHECK(renderer_settings.threads==workers && renderer_settings.upscale==1);
    const char *modes[]={"on","off"};
    for (unsigned t=0;t<2;++t) {
        timing=modes[t];renderer_read_options(environment);
        CHECK(renderer_settings.per_cycle_timing==(t==0));
        CHECK(renderer_component_timing());
    }
    timing="compatible";renderer_read_options(environment);
    CHECK(renderer_settings.per_cycle_timing);
    timing="off";renderer_read_options(environment);
    timing="fast";filter=dedither=divot="disabled";overscan="enabled";bob="bob";
    renderer_read_live_options(environment);
    CHECK(!renderer_settings.per_cycle_timing);
    CHECK(renderer_settings.threads==workers && renderer_settings.upscale==1);
    CHECK(!renderer_settings.vi_filter && !renderer_settings.dedither && !renderer_settings.blur);
    CHECK(renderer_settings.overscan && renderer_settings.bob && renderer_settings.native_lod);
    CHECK(retired_queries==0);
}

static void check_raster(unsigned scale, unsigned workers)
{
    enum { RAM_BYTES = 0x4000, TEXELS = 0x1000, COPY_DITHER = 0x2000,
           COPY_FIXED = 0x2100, COPY_BYPASS = 0x2200, TRIANGLES = 0x3000,
           FILL = 0x3100 };
    static const uint32_t commands[] = {
        0x3d88000f, TEXELS,                  /* I8 texture image, 16 texels. */
        0x35880400, 0,
        0x34000000, 0x0003c000,
        0x3f08000c, COPY_BYPASS,             /* 8-bit destination, stride 13. */
        0x39000000, 0xff,
        0x2f200000, 0,
        0x24028014, 0x00004004, 0, 0,       /* x = 1..10, y = 1..5. */
        0x3f08000c, COPY_FIXED,
        0x39000000, 0x80,
        0x2f200000, 1,
        0x24028014, 0x00004004, 0, 0,
        0x3f08000c, COPY_DITHER,
        0x39000000, 0xff,
        0x2f200000, 3,
        0x24028014, 0x00004004, 0, 0,
        0x3d100003, TEXELS + 16,            /* RGBA16 texture, four distinct texels. */
        0x35100200, 2u << 4,               /* Mask S to two bits. */
        0x34000000, 0x0000c000,
        0x3f100007, TRIANGLES,
        0x2f080cf0, 0,                     /* Perspective, point sample, no dithering. */
        0x0a800004, 0, 4u << 16, 0, 0, 0, 4u << 16, 0,
        20000u << 16, 16384u << 16, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0,
        0x0a800008, 0x00040004, 4u << 16, 0, 0, 0, 4u << 16, 0,
        (uint32_t)(uint16_t)-20000 << 16, 16384u << 16, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0,
        0x29000000, 0
    };
    uint32_t ram[RAM_BYTES / 4] = {0};
    uint8_t hidden[RAM_BYTES / 2] = {0};
    memcpy(ram, commands, sizeof(commands));
    memset((uint8_t *)ram + TEXELS, 0x80, 16);
    ram[(TEXELS + 16) / 4] = 0xf80107c1;
    ram[(TEXELS + 20) / 4] = 0x003fffff;
    uint32_t current = 0, end = sizeof(commands), status = 0, mi_irq = 0;
    sr_host_interface host = {
        .scale = scale, .workers = workers,
        .rdram = (uint8_t *)ram, .rdram_size = sizeof(ram),
        .hidden_rdram = hidden, .hidden_rdram_size = sizeof(hidden),
        .dp_regs = {[SR_DP_CURRENT] = &current, [SR_DP_END] = &end, [SR_DP_STATUS] = &status},
        .mi_intr_reg = &mi_irq,
    };
    sr_threads_init(workers);
    sr_context *ctx = sr_create(&host);
    CHECK(ctx && sr_process_rdp_list(ctx) == SR_OK);
    sr_flush(ctx);

    /* One deterministic threshold per aligned word. The RTL rotates it by
     * two further bits per byte, including across the unaligned row starts. */
    static const uint16_t dither_masks[] = {0, 0x0b0, 0x3a8, 0x730, 0x784, 0x352, 0};
    const uint8_t *bytes = (const uint8_t *)ram;
    for (unsigned y = 0; y < sizeof(dither_masks) / sizeof(*dither_masks); y++) {
        for (unsigned x = 0; x < 13; x++) {
            const unsigned slot = 13 * y + x;
            const uint8_t copied = x >= 1 && x <= 10 && y >= 1 && y <= 5 ? 0x80 : 0;
            const uint8_t dithered = dither_masks[y] & (1u << x) ? 0x80 : 0;
            CHECK(bytes[(COPY_BYPASS + slot) ^ 3u] == copied);
            CHECK(bytes[(COPY_FIXED + slot) ^ 3u] == copied);
            CHECK(bytes[(COPY_DITHER + slot) ^ 3u] == dithered);
        }
    }
    /* S/W is +40000 or -40000 before the sampler's signed 16-bit clamp.
     * The masked addresses must be texel 3 (white) and texel 0 (red). */
    for (unsigned sample = 0; sample < scale * scale; sample++) {
        CHECK(sr_debug_read_sample(ctx, TRIANGLES + 2, sample) == 0xffff);
        CHECK(sr_debug_read_sample(ctx, TRIANGLES + 18, sample) == 0xf801);
    }

    static const uint32_t flush_commands[] = {
        0x3f100007, FILL,
        0x2f300000, 0,
        0x37000000, 0x07c107c1,
        0x24000000, 0, 0x37000000, 0xf801f801, /* Payload must be discarded as part of the rectangle. */
        0x36000000, 0,
        0x29000000, 0,
        0x36004000, 0x00004000, /* Fill x=1 after clearing FLUSH. */
        0x29000000, 0,
    };
    memcpy(ram, flush_commands, sizeof(flush_commands));
    current = 0;
    end = sizeof(flush_commands) - 16;
    status = 0x004;
    mi_irq = 0;
    CHECK(sr_process_rdp_list(ctx) == SR_OK && (mi_irq & 0x20));
    CHECK(sr_debug_read_sample(ctx, FILL, 0) == 0);
    status = 0;
    end = sizeof(flush_commands);
    mi_irq = 0;
    CHECK(sr_process_rdp_list(ctx) == SR_OK && (mi_irq & 0x20));
    for (unsigned sample = 0; sample < scale * scale; sample++) {
        CHECK(sr_debug_read_sample(ctx, FILL, sample) == 0);
        CHECK(sr_debug_read_sample(ctx, FILL + 2, sample) == 0x07c1);
    }
    /* The last image read supplies the next forced blend. Alternate
     * input rows so picking a worker by completion order is observable.
     * The latch must hold the input color, before the first blend. */
    enum { BLEND = 0x3200 };
    static const uint32_t blend_commands[] = {
        0x3f100007, BLEND,
        0x2d000000, 0x00020040,           /* 8 x 16 pixels. */
        0x3c000000, (3u << 6) | 3u,      /* Primitive RGB and alpha. */
        0x3a000000, 0x00000080,           /* Half-transparent black. */
        0x2f000cf0, 0x00504548,           /* Force blend, image read. */
        0x36020020, 0,
        0x2f000cf0, 0x00504508,           /* Same blend, image read off. */
        0x36020040, 0x00000020,
        0x29000000, 0,
    };
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 4; ++x)
            ram[BLEND / 4 + 4 * y + x] = (y & 1) ? 0xf801f801 : 0x003f003f;
    memcpy(ram, blend_commands, sizeof(blend_commands));
    current = status = mi_irq = 0;
    end = sizeof(blend_commands);
    CHECK(sr_process_rdp_list(ctx) == SR_OK && (mi_irq & 0x20));
    for (unsigned sample = 0; sample < scale * scale; ++sample) {
        uint32_t value = sr_debug_read_sample(ctx, BLEND + 8 * 16, sample);
        CHECK((value >> 11) >= 15 && (value >> 11) <= 16 && !(value & 0x7fe));
    }
    sr_destroy(ctx);
    printf("Copy alpha compare, perspective texture clamp, memory color and DPC flush: %ux, %u workers passed.\n",
           scale, workers);
}

static void check_scanout(unsigned scale, unsigned workers, unsigned format)
{
    const unsigned bytes = 1024 * 1024, origin = 0x1000;
    uint8_t *ram = calloc(1, bytes), *hidden = malloc(bytes / 2);
    CHECK(ram && hidden); memset(hidden, 4, bytes / 2);
    for (unsigned i = 0; i < 320 * 241; ++i)
        ((uint32_t *)(ram + origin))[i] = format == 2 ? 0xfc11fc11 : 0xff8040ff;
    uint32_t regs[SR_VI_REGISTER_COUNT] = {0};
    regs[SR_VI_STATUS] = 0x1001c | format;
    regs[SR_VI_ORIGIN] = origin; regs[SR_VI_WIDTH] = 320;
    regs[SR_VI_V_SYNC] = 525;
    regs[SR_VI_H_START] = ((format == 2 ? 108u : 32u) << 16) | 748u;
    regs[SR_VI_V_START] = (34u << 16) | 514u;
    regs[SR_VI_X_SCALE] = 0x200; regs[SR_VI_Y_SCALE] = 0x400;
    sr_host_interface host = {0};
    host.scale = scale; host.workers = workers;
    host.rdram = ram; host.rdram_size = bytes;
    host.hidden_rdram = hidden; host.hidden_rdram_size = bytes / 2;
    for (unsigned i = 0; i < SR_VI_REGISTER_COUNT; ++i) host.vi_regs[i] = &regs[i];
    sr_threads_init(workers);
    sr_context *ctx = sr_create(&host); CHECK(ctx);
    sr_vi_frame_info info;
    CHECK(sr_get_vi_frame_info(ctx, &info) == SR_OK && info.display);
    sr_rgba8 *pixels = malloc((size_t)info.width * info.height * sizeof(*pixels));
    CHECK(pixels);
    sr_framebuffer out = {pixels, info.width, info.height, info.width, false};
    CHECK(sr_update_screen(ctx, &out) == SR_OK && out.valid);
    const unsigned sample = scale * scale - 1;
    uint32_t retained = sr_debug_read_sample(ctx, origin, sample);
    CHECK(retained != 0);
    size_t state_size = sr_state_snapshot_size();
    void *before = malloc(state_size), *after = malloc(state_size);
    CHECK(before && after);
    for (unsigned cycle = 0; cycle < 4; ++cycle) {
        CHECK(sr_save_state(ctx, before, state_size) == SR_OK);
        sr_set_vi_filters(ctx, false, cycle & 1, cycle & 2);
        CHECK(sr_save_state(ctx, after, state_size) == SR_OK);
        CHECK(!memcmp(before, after, state_size));
        CHECK(sr_debug_read_sample(ctx, origin, sample) == retained);
        /* Also cover the separate horizontal window used for mid-field writes. */
        sr_vi_scanline_regs window = {100, regs[SR_VI_H_START], regs[SR_VI_X_SCALE]};
        CHECK(sr_set_vi_scanline_registers(ctx, &window, 1) == SR_OK);
        CHECK(sr_get_vi_frame_info(ctx, &info) == SR_OK && info.display);
        CHECK(sr_update_screen(ctx, &out) == SR_OK && out.valid);
        for (unsigned y = 0; y < info.height; y += scale) {
            for (unsigned x = info.active_x_begin; x < info.active_x_end; ++x) {
                sr_rgba8 p = pixels[(size_t)y * info.width + x];
                if (p.r != (format == 2 ? 248 : 255) || p.g != 128 || p.b != 64)
                    fprintf(stderr, "scale=%u workers=%u format=%u cycle=%u x=%u y=%u RGB=%u,%u,%u\n",
                            scale, workers, format, cycle, x, y, p.r, p.g, p.b);
                CHECK(p.r == (format == 2 ? 248 : 255) && p.g == 128 && p.b == 64);
            }
        }
        CHECK(regs[SR_VI_STATUS] == (0x1001c | format));
        sr_set_vi_filters(ctx, true, true, true);
        CHECK(sr_get_vi_frame_info(ctx, &info) == SR_OK);
        CHECK(sr_update_screen(ctx, &out) == SR_OK && out.valid);
        CHECK(pixels[96u * scale].g > 128); /* Gamma restored. */
    }
    /* Preserve the real hardware replicate-fetch quirk when requested by ROM. */
    regs[SR_VI_STATUS] = 0x300 | format;
    CHECK(sr_get_vi_frame_info(ctx, &info) == SR_OK);
    CHECK(sr_update_screen(ctx, &out) == SR_OK && out.valid);
    if (scale == 1) CHECK(pixels[format == 2 ? 192 : 160].r == 0);
    sr_destroy(ctx); free(before); free(after); free(pixels); free(hidden); free(ram);
    printf("VI toggle, scanline windows and retained state: %ux, %u workers, RGBA%u passed.\n",
           scale, workers, format == 2 ? 16 : 32);
}

int main(void)
{
    check_options();
    for (unsigned scale = 1; scale <= 4; scale *= 2) {
        check_raster(scale, 1);
        check_raster(scale, 6);
        for (unsigned format = 2; format <= 3; ++format) {
            check_scanout(scale, 1, format);
            check_scanout(scale, 6, format);
        }
    }
    puts("SoftRDP-only options, default Cycle toggle and live VI checks passed.");
    return 0;
}

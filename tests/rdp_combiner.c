/* Differential checks against the scalar RDP equations. */
#include <assert.h>
#include <stdio.h>
#include "../src/device/rcp/rdp/softrdp/upstream/core/stage_front.h"

static void check_cycle(rdp_combiner_cycle cycle, enum stage_direct_kind expected)
{
    const stage_combiner_ops ops = stage_combiner_ops_prepare(&cycle);
    const enum stage_direct_kind kind = stage_direct_select(&ops, true);
    assert(kind == expected);
    if (kind != STAGE_DIRECT_SHADE)
        assert(stage_direct_select(&ops, false) == STAGE_DIRECT_NONE);
    for (unsigned t = 0; t < 256; ++t)
    for (unsigned s = 0; s < 256; ++s) {
        const stage_combiner_inputs inputs = {
            .shade = {s, 255 - s, s ^ 0xa5, s ^ 0x55},
            .texel0 = {t, t ^ 0x5a, 255 - t, t ^ 0xaa}
        };
        stage_combined ref = {0};
        stage_combine_cycle(&cycle, &inputs, &ref);
        const rdp_color direct = stage_direct_color(kind, inputs.texel0, inputs.shade);
        assert(direct.r == stage_combiner_clamp9(ref.r));
        assert(direct.g == stage_combiner_clamp9(ref.g));
        assert(direct.b == stage_combiner_clamp9(ref.b));
        assert(direct.a == stage_combiner_clamp9(ref.a));
    }
}

int main(void)
{
    const unsigned t = RDP_COMBINER_TEXEL0_RGB, s = RDP_COMBINER_SHADE_RGB;
    const unsigned ta = RDP_COMBINER_TEXEL0_ALPHA, sa = RDP_COMBINER_SHADE_ALPHA;
    check_cycle((rdp_combiner_cycle){0,0,0,t, 0,0,0,ta}, STAGE_DIRECT_TEXEL);
    check_cycle((rdp_combiner_cycle){0,0,0,s, 0,0,0,sa}, STAGE_DIRECT_SHADE);
    check_cycle((rdp_combiner_cycle){t,0,s,0, ta,0,sa,0}, STAGE_DIRECT_PRODUCT);
    check_cycle((rdp_combiner_cycle){s,0,t,0, sa,0,ta,0}, STAGE_DIRECT_PRODUCT);
    check_cycle((rdp_combiner_cycle){t,0,s,0, 0,0,0,ta}, STAGE_DIRECT_PRODUCT_TEX_ALPHA);
    check_cycle((rdp_combiner_cycle){s,0,t,0, 0,0,0,sa}, STAGE_DIRECT_PRODUCT_SHADE_ALPHA);
    const rdp_combiner_cycle other = {t,0,s,0, ta,0,sa,ta};
    const stage_combiner_ops ops = stage_combiner_ops_prepare(&other);
    assert(stage_direct_select(&ops, true) == STAGE_DIRECT_NONE);
    for (uint32_t i = 0; i < 65536; ++i) {
        const sr_attr attr = {.r = (int32_t)(i << 16), .g = (int32_t)(~i << 16),
                              .b = (int32_t)(i * 0x357ba71du), .a = (int32_t)(i * 0x875aaf43u)};
        const sr_rgba shade = stage_full_shade(&attr);
        assert(shade.r == stage_shade_u8(attr.r) && shade.g == stage_shade_u8(attr.g));
        assert(shade.b == stage_shade_u8(attr.b) && shade.a == stage_shade_u8(attr.a));
    }
    puts("RDP combiner and shade match scalar equations.");
    return 0;
}

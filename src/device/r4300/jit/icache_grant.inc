/* Mirror r4300_icache_read_cycles on the native miss path. The callers
 * provide two free temporaries and the actual (possibly indirect) target
 * line. The pending issue count excludes clocks after the fetch. */
template<class LoadLine>
static void emit_icache_grant(const n64emujit_config *config, int cost, int elapsed, int temp,
                              int state, int clocks, unsigned unissued, LoadLine load_line)
{
    if (config->compat_issue_clock) return;
    emit_mem_imm(0xf7, 0, 0, state, -1, 0, offsetof(r4300_core, dcache_refill_row), R4300_UNCACHED_GRANT);
    auto *cached = emit_jump(4);
    emit_mem(0x8b, 1, elapsed, state, -1, 0, offsetof(r4300_core, cp0.count_clock));
    emit_shift_reg(elapsed, 4, 1, 1);
    emit_mem(0x8b, 0, temp, state, -1, 0, offsetof(r4300_core, cp0.count_phase));
    emit_reg_op(0x01, temp, elapsed, 1);
    emit_reg_op(0x01, clocks, elapsed, 1);
    if (unissued) emit_addimm64(elapsed, -int(unissued), elapsed);
    emit_shift_reg(elapsed, 4, 1, 1);
    emit_mem(0x8b, 1, temp, state, -1, 0, offsetof(r4300_core, dcache_refill_end));
    emit_reg_op(0x85, temp, temp, 1);
    auto *reset = emit_jump(4);
    emit_reg_op(0x29, temp, elapsed, 1);
    emit_imm_op(7, elapsed, R4300_ICACHE_GRANT_WINDOW, 1);
    auto *expired = emit_jump(7);

    load_line(temp);
    emit_shift_reg(temp, 5, 6, 0);  // 32-byte line to 2 KiB row
    emit_imm_op(4, temp, 1, 0);
    emit_imm_op(1, temp, config->physical_page << 1, 0);
    emit_mem(0x8b, 0, elapsed, state, -1, 0, offsetof(r4300_core, dcache_refill_row));
    emit_shift_reg(elapsed, 5, 1, 0);
    emit_imm_op(4, elapsed, 4095, 0);
    emit_reg_op(0x31, temp, elapsed, 0);
    emit_imm_op(7, elapsed, 512, 0);
    auto *other_bank = emit_jump(3);
    emit_addimm(cost, R4300_ICACHE_HANDOFF_CYCLES, cost);
    emit_reg_op(0x85, elapsed, elapsed, 0);
    auto *open = emit_jump(4);
    emit_addimm(cost, R4300_ICACHE_ROW_CYCLES, cost);
    patch_jump(open, out);
    patch_jump(other_bank, out);
    patch_jump(expired, out);
    patch_jump(reset, out);
    patch_jump(cached, out);
}

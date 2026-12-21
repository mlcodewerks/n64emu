# ROM-free component suite. Invoke from repository root: make -f tests/unit.mk check-unit
OUT ?= tests/.build
PYTHON ?= python
TEST_JOBS ?= 1
override CFLAGS += -UNDEBUG
override CXXFLAGS += -UNDEBUG
include benchmarks/accurate-perf/checks.mk
.DEFAULT_GOAL := check-unit
UNIT_CPU_OBJECTS := $(filter-out $(OUT)/benchmarks/accurate-perf/cpu_cache_checks.o,$(CPU_OBJECTS)) $(CPU_JIT_OBJECTS)
UNIT_EXES := $(OUT)/cpu-operations$(EXE) $(OUT)/interrupts$(EXE) $(OUT)/off-poll$(EXE) $(OUT)/storage-devices$(EXE) $(OUT)/controllers$(EXE) $(OUT)/gb-clock$(EXE)
UNIT_EXES += $(OUT)/timing$(EXE) $(OUT)/off-profiles$(EXE)
UNIT_EXES += $(OUT)/audio-timing$(EXE)
UNIT_EXES += $(OUT)/compatible-caches$(EXE)
ifneq (,$(FPU_PREPARE_CHECK))
UNIT_EXES += $(OUT)/compatible-fpu-prepare$(EXE) $(OUT)/compatible-fpu-mixed$(EXE)
endif
UNIT_EXES += $(OUT)/memory-mapping$(EXE) $(OUT)/pif-channels$(EXE) $(OUT)/disk-geometry$(EXE)
UNIT_EXES += $(OUT)/rcp-devices$(EXE)
UNIT_EXES += $(OUT)/rdp-registers$(EXE)
UNIT_EXES += $(OUT)/rdp-combiner$(EXE)
UNIT_EXES += $(OUT)/cheats$(EXE)
UNIT_EXES += $(OUT)/timing-policy$(EXE) $(OUT)/usf-timing-policy$(EXE)
UNIT_EXES += $(OUT)/off-fp-status$(EXE)
UNIT_EXES += $(OUT)/software-framebuffer$(EXE)
UNIT_EXES += $(foreach s,1 2 4,$(OUT)/overscan-vi-s$(s)$(EXE))
$(OUT)/rdp-combiner$(EXE): tests/rdp_combiner.c $(wildcard src/device/rcp/rdp/softrdp/upstream/core/*.h) src/device/rcp/rdp/softrdp/simd.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -O2 -std=c17 -DSOFTRDP_SCALE=1 $< -o $@
define overscan_vi_rule
$(OUT)/overscan-vi-s$(1)$(EXE): tests/overscan_vi.c $$(wildcard src/device/rcp/rdp/softrdp/upstream/core/*.[ch]) $$(wildcard src/device/rcp/rdp/softrdp/*.h) | $(OUT)
	$$(CC) $$(CFLAGS) $$(INCLUDES) -O2 -std=c17 -flto -fwhole-program -DSOFTRDP_SCALE=$(1) $$< -o $$@
endef
$(foreach s,1 2 4,$(eval $(call overscan_vi_rule,$(s))))
UNIT_EXES += $(OUT)/input$(EXE)
$(OUT)/audio-timing$(EXE): tests/audio_timing.c src/core/audio.c src/core/audio.h src/core/audio_recovery.h src/libretro_audio.inc src/device/rcp/rcp.h \
    deps/libretro-common/audio/resampler/drivers/sinc_resampler.c deps/libretro-common/memmap/memalign.c \
    deps/libretro-common/audio/conversion/float_to_s16.c deps/libretro-common/audio/conversion/s16_to_float.c | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -O2 -std=gnu99 -DM64P_AUDIO_SYNC_TRACE $(filter %.c,$^) -lm -o $@
UNIT_EXES += $(OUT)/renderer-options$(EXE) $(OUT)/usf-renderer-options$(EXE)
$(OUT)/input$(EXE): tests/input.c src/core/input.c src/core/input.h src/core/backend.h deps/libretro-common/include/libretro.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -O2 -std=gnu99 $(filter %.c,$^) -lm -o $@
$(OUT)/software-framebuffer$(EXE): tests/software_framebuffer.c src/device/rcp/rdp/softrdp/adapter.c src/device/rcp/rdp/softrdp/presenter.c src/device/rcp/rdp/softrdp/upstream/present/sr_field_output.c $(wildcard src/device/rcp/rdp/softrdp/*.h) $(wildcard src/device/rcp/rdp/softrdp/upstream/core/*.h) src/device/rcp/rdp/softrdp/upstream/present/sr_field_output.h deps/libretro-common/include/libretro.h | $(OUT)
	$(CC) $(CFLAGS) -Ideps/libretro-common/include -O2 -std=c17 -flto -fwhole-program $(filter-out %/adapter.c,$(filter %.c,$^)) -o $@
$(OUT)/timing-policy$(EXE): tests/timing_policy.c src/device/r4300/memory_timing.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -O2 -std=gnu99 $< -o $@
$(OUT)/usf-timing-policy$(EXE): tests/timing_policy.c src/device/r4300/memory_timing.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -DN64EMU_USF -O2 -std=gnu99 $< -o $@
$(OUT)/rdp-registers$(EXE): tests/rdp_registers.c tests/support.c src/device/rcp/rdp/rdp_core.c $(wildcard src/device/rcp/rdp/*.h) src/device/rcp/rsp/p_rsp/dpc_bridge.h tests/support.h tests/headless.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -DHAVE_PARALLEL_RSP -O2 -std=gnu99 -flto -fwhole-program $(filter %.c,$^) -lm -o $@
UNIT_DEVICE_HEADERS := $(wildcard src/device/*.h) $(wildcard src/device/rcp/*.h) $(wildcard src/device/r4300/*.h) $(wildcard src/core/*.h)
$(OUT)/cheats$(EXE): tests/cheats.c src/core/cheats.c $(UNIT_DEVICE_HEADERS) src/device/rcp/rdp/fb.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -O2 -std=gnu99 $(filter %.c,$^) -o $@
$(OUT)/rdp-registers$(EXE) $(OUT)/rcp-devices$(EXE) $(OUT)/memory-mapping$(EXE) $(OUT)/pif-channels$(EXE) $(OUT)/disk-geometry$(EXE) $(OUT)/storage-devices$(EXE): $(UNIT_DEVICE_HEADERS)
$(OUT)/rcp-devices$(EXE): tests/rcp_devices.c tests/support.c src/device/rcp/rcp.c src/device/rcp/rsp/rsp_core.c src/device/rcp/rsp/rsp_dma_memory.c src/core/file.c tests/support.h tests/headless.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -O2 -std=gnu99 -flto -fwhole-program $(filter %.c,$^) -lm -o $@
$(OUT)/memory-mapping$(EXE): tests/memory_mapping.c tests/support.c src/device/memory.c tests/support.h tests/headless.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -O2 -std=gnu99 -flto -fwhole-program $(filter %.c,$^) -o $@
$(OUT)/pif-channels$(EXE): tests/pif_channels.c tests/support.c src/device/pif.c tests/support.h tests/headless.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -O2 -std=gnu99 -flto -fwhole-program $(filter %.c,$^) -o $@
$(OUT)/disk-geometry$(EXE): tests/disk_geometry.c tests/support.c src/device/disk.c src/device/dd_controller.c tests/support.h tests/headless.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -O2 -std=gnu99 -flto -fwhole-program $(filter %.c,$^) -o $@
$(OUT)/timing$(EXE): $(OUT)/tests/timing.o $(UNIT_CPU_OBJECTS)
	$(CXX) $^ -Wl,--gc-sections -lm -o $@
$(OUT)/off-fp-status$(EXE): $(OUT)/tests/off_fp_status.o $(UNIT_CPU_OBJECTS)
	$(CXX) $^ -Wl,--gc-sections -lm -o $@
$(OUT)/compatible-caches$(EXE): $(OUT)/tests/compatible_caches.o $(UNIT_CPU_OBJECTS)
	$(CXX) $^ -Wl,--gc-sections -lm -o $@
$(OUT)/cpu-operations$(EXE): $(OUT)/tests/cpu_operations.o $(UNIT_CPU_OBJECTS)
	$(CXX) $^ -Wl,--gc-sections -lm -o $@
$(OUT)/interrupts$(EXE): $(OUT)/tests/interrupts.o $(UNIT_CPU_OBJECTS)
	$(CXX) $^ -Wl,--gc-sections -lm -o $@
$(OUT)/off-profiles$(EXE): $(OUT)/tests/off_profiles.o $(UNIT_CPU_OBJECTS)
	$(CXX) $^ -Wl,--gc-sections -lm -o $@
$(OUT)/off-poll$(EXE): $(OUT)/benchmarks/fast-timing-study/off_poll_checks.o $(UNIT_CPU_OBJECTS)
	$(CXX) $^ -Wl,--gc-sections -lm -o $@
$(OUT)/storage-devices$(EXE): tests/storage_devices.c tests/support.c src/device/cart.c tests/headless.h tests/support.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -O2 -std=gnu99 -flto -fwhole-program $(filter %.c,$^) -lm -o $@
$(OUT)/controllers$(EXE): $(OUT)/tests/controllers.o $(OUT)/tests/support.o $(OUT)/src/device/controllers.o $(OUT)/src/device/gb.o
	$(CC) $^ -Wl,--gc-sections -lm -o $@
$(OUT)/gb-clock$(EXE): $(OUT)/tests/gb_clock.o $(OUT)/tests/support.o $(OUT)/src/device/gb.o
	$(CC) $^ -Wl,--gc-sections -lm -o $@
.PHONY: check-unit check-new check-jit-renderer
JIT_RENDERER_NAMES := cpu-cache-checks compatible-caches off-profiles cpu-operations timing interrupts \
    rsp-checks vector-checks mixed-checks rdp-registers rdp-combiner software-framebuffer \
    $(foreach s,1 2 4,overscan-vi-s$(s))
check-jit-renderer: $(addprefix $(OUT)/,$(addsuffix $(EXE),$(JIT_RENDERER_NAMES)))
	$(PYTHON) tests/run.py --out $(OUT) --jobs $(TEST_JOBS) $^
check-new: $(UNIT_EXES)
	$(PYTHON) tests/run.py --out $(OUT) --jobs $(TEST_JOBS) $(UNIT_EXES)
BASE_NAMES := jit-emit-checks boot-timing-checks rdram-checks cart-dongle-checks rom-database-checks jit-memory-emit-checks jit-source-checks resume-guard-checks jit-arena-checks mapped-data-checks arm64-emit-checks native-hot-checks rsp-simd-checks precise-nop-checks rsp-poll-checks cpu-cache-checks cycle-pipeline-checks worker-pool-checks mixed-checks rsp-checks vector-checks
BASE_EXES := $(addprefix $(OUT)/,$(addsuffix $(EXE),$(BASE_NAMES))) $(FPU_PREPARE_CHECK) $(MAPPED_FPU_CHECK) $(FP_BRANCH_CHECK) $(FP_MIXED_CHECK) $(FP_EXACT_CHECK) $(FP_ENVIRONMENT_CHECK) $(FP_DELAY_ZERO_CHECK) $(TRAPPING_ALU_CHECK) $(AFFINITY_CHECK)
EXTRA_NAMES := regressions step-jit step-interpreter signal-checks ai-fifo-checks fb-notifications rdp-portable rdp-short-span $(foreach s,1 2 4,scanlines-s$(s) fill-ownership-s$(s) copy-ownership-s$(s))
EXTRA_EXES := $(addprefix $(OUT)/extra/,$(addsuffix $(EXE),$(EXTRA_NAMES)))
.PHONY: extra-build
extra-build:
	$(MAKE) -f tests/extras.mk OUT=$(OUT)/extra all
check-unit: all $(UNIT_EXES) extra-build
	$(PYTHON) tests/check_rdp_header.py
	$(PYTHON) -m unittest discover -s tests -p test_recording_timing.py
	$(PYTHON) tests/run.py --out $(OUT) --jobs $(TEST_JOBS) $(BASE_EXES) $(UNIT_EXES) $(EXTRA_EXES)
-include $(wildcard $(OUT)/tests/*.d) $(wildcard $(OUT)/src/device/*.d)
-include $(OUT)/benchmarks/fast-timing-study/off_poll_checks.d

$(OUT)/compatible-fpu-prepare$(EXE): $(OUT)/tests/compatible_fpu_prepare.o $(UNIT_CPU_OBJECTS)
	$(CXX) $^ -Wl,--gc-sections -lm -o $@

$(OUT)/compatible-fpu-mixed$(EXE): $(OUT)/tests/compatible_fpu_mixed.o $(UNIT_CPU_OBJECTS)
	$(CXX) $^ -Wl,--gc-sections -lm -o $@

$(OUT)/renderer-options$(EXE): tests/renderer_options.c src/renderer_options.c src/renderer_options.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -O2 -std=gnu99 $(filter %.c,$^) -o $@
$(OUT)/usf-renderer-options$(EXE): tests/renderer_options.c src/renderer_options.c src/renderer_options.h | $(OUT)
	$(CC) $(CFLAGS) $(INCLUDES) -DN64EMU_USF -O2 -std=gnu99 $(filter %.c,$^) -o $@

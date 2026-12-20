# Component tests

From the repository root, with GNU Make, GCC/G++, Python 3 and the project's
dependencies available:

```sh
make test -j6
```

On Windows use the MSYS2 MinGW64 toolchain. In PowerShell, for the installation
used here:

```powershell
$env:PATH = 'C:\msys64\mingw64\bin;C:\msys64\usr\bin;' + $env:PATH
bash -c 'make test -j6 CC=gcc CXX=g++'
```

No game ROMs, disk images, frontend, display, audio device or network access are
needed. Assertions remain enabled even when release compiler flags define
`NDEBUG`. The runner executes an explicit manifest, reports every failure,
limits each executable to 600 seconds and retains per-test output and
`results.json` in `tests/.build/`. Build failures stop before execution.
Tests run serially by default; `TEST_JOBS=4` enables concurrent independent
processes. These are correctness checks, not host performance measurements.
Overscan regressions verify production NTSC/PAL VI bounds at 1x/2x/4x,
pixel-exact cropping and live toggles, progressive/weave/bob output, retained
fields, frontend buffer pitches and fallback buffers, and option registration.
The larger FPU suites can take several minutes each. Serial execution avoids
competition between their page-protection and memory-intensive fixtures.
The test-only root target keeps the core's generated build configuration intact.
The current manifest excludes GLRDP parser/binding tests because GLRDP and the
legacy GPU renderers and their source files have been removed. Earlier validation
reports retain those historical results.
The generated AI fixture extracts the production AI implementation on each
source change; it does not maintain a second FIFO implementation.
The suite also verifies that the standalone RDP tests use the production timing
model, including its BSD 3-Clause license annotation.
Mario Kart's optional existing-save/reopen integration regression is documented
in [the saved boot check](../benchmarks/MARIO_KART_SAVE_BOOT.md); it requires a
locally supplied USA ROM and checks that timing Off reaches the demo race.

For just the new device/CPU checks:

```sh
make -f tests/unit.mk check-new -j6
```

Run the CPU and RSP JIT comparisons, RDP combiner checks, framebuffer tests
and VI scanout checks together with this target.

```sh
make -f tests/unit.mk check-jit-renderer -j6
```

On x64 the RSP JIT selects the host SIMD level at runtime. Set
`N64EMU_RSP_SIMD` to `sse2`, `ssse3`, `sse41` or `sse42` to exercise a lower
level. To check the AVX2 VI paths on a supporting host, build in a separate
output directory with `OUT=tests/.build/avx2 CFLAGS=-mavx2`.

For a CPU memory benchmark, run the built `cpu-cache-checks` executable with
`N64EMU_CPU_BENCH` set to `load`, `store`, `fastmem` or `fastmem-store`.
Each run reports generated code size, elapsed time for 64 million memory
accesses and the resulting CPU state. Leave this variable unset when running
the differential tests.

| Component | Checks included in `make test` |
| --- | --- |
| CPU integer operations | Independent result vectors in Accurate and Off; shifts, arithmetic, branches/annulled delay slots, links, multiply/divide, zero register, overflow, alignment and privilege exceptions |
| CP0 and interrupts | Queue ordering, Count wrap, save/restore, duplicate events, IE/EXL/ERL and masks, EPC/BD, deferred interrupts and delay slots |
| CPU timing | Instruction and FPU latency, cacheless RAM estimates, half-clock phase, monotonic clock, Count writes/wrap, MMIO, pipeline hazards, instruction fetch and prefetch across posted stores, SDK poll shortcut versus ordinary execution, separate game/USF policy builds |
| Caches, TLB and JIT | Existing precise/native state and clock comparisons, cache/write-buffer/coherence, mapped/uncached memory, protection faults, event exits, arena and resume guards |
| Floating point | Existing native/precise value, FCR31, exception, rounding and host FP environment tests; mapped execution and branch/delay-slot paths |
| RDRAM and memory map | RDRAM register/data tests; inclusive region dispatch, masked writes, live remapping and fastmem invalidation |
| MI/RI | Interrupt masks and commands, MI address mirrors, RI reset values, writable bits and derived status |
| PI/SI | DMA orchestration, transfer data, PIF address and data latches, busy rejection, scheduled completion, IRQ and acknowledgement with mocked CPU, renderer and Joybus boundaries |
| VI | 1,000 exact fractional field periods, Count-register independence, current half-line, register mirrors, diagnostic buffer access and renderer change notifications |
| AI | Two-entry FIFO, sample fetch visibility, status bits, bit-rate reset, deadlines and monotonic clock |
| RCP diagnostics | IMEM and TMEM self-test controls, completion timing and bank flags, staged span-buffer writes and hidden bits |
| PIF/Joybus | Valid command processing, channel skipping/termination and 2,262 malformed packet/bounds/stale-channel cases |
| Controllers/paks | Input/status/error handling, independent pak CRC oracle, final pak block, rumble and Transfer Pak control |
| Libretro input | ares stick vectors, all four ports, bitmask and individual buttons, exhaustive axis sweep and octagonal gate bounds |
| Cartridge saves | EEPROM sizes and boundary writes, FlashRAM program/erase/ID DMA and persistence, SRAM masked writes; existing dongle and ROM database tests |
| Game Boy cartridge | MBC1 bank switching, RAM write protection/persistence, RTC 255/511-day rollover, elapsed days and latched reads |
| 64DD | All 30,212 logical/physical address round trips across seven geometries, total sizes, controller reset buffers and ROM reads |
| RSP | Scalar/vector interpreter and JIT suites, polling, signal and single-step conformance; 442,368 AVX2 pair, element-selection, alias and dependency cases |
| RDP/rendering | DPC flag commands, start latch/alignment, read-only registers, unfreeze notifications, clock wrap/restore, DPS masks; portable timing/short spans, command parser/TMEM, framebuffer notifications, scanline/fill/copy ownership at 1x/2x/4x and mocked GL state bindings |
| Host scheduling | Worker pool and Windows affinity scope |

This is broad component regression coverage, not exhaustive opcode or hardware
conformance. Native execution is validated on the host architecture; the ARM64
emitter check on x64 only inspects generated instructions. GPU driver integration,
frontend lifecycle/serialization round trips, every cartridge mapper and full
disk-command/RTC behavior need separate integration checks. Game replay and
audio starvation comparisons remain in
[the timing study](../benchmarks/fast-timing-study/README.md).

Accurate CPU timing is not changed to satisfy these tests. The older standalone
`benchmarks/cpu_timing.c` main uses a historical flat-clock fixture; this suite
reuses its architectural checks and verifies current Accurate/Off timing in
`tests/timing.c` and the existing cache/FPU suites instead.

## External N64 test ROMs

The optional headless runner uses the standalone core, cycle timing on, and
one controller. Supply your own Accu64 (01878c9 or b1da532), hacktarux Systembench
(e4ea4d1), or n64-systemtest images. These checks are separate from
`make test`. From the repository root in PowerShell with MSYS2 UCRT64 installed,
use the following commands with your local ROM paths.

```powershell
$env:PATH = 'C:\msys64\ucrt64\bin;C:\msys64\usr\bin;' + $env:PATH
$out = 'build/rom-tests'
New-Item -ItemType Directory -Force $out | Out-Null
python standalone/tools/build_core.py "$out/core.a"
gcc -O2 -Isrc tests/rom_runner.c "$out/core.a" -static -lstdc++ -lwinpthread -o "$out/rom_runner.exe"
python tests/run_roms.py --runner "$out/rom_runner.exe" --out $out `
    --accu roms/accu64.z64 --bench roms/n64-systembench.z64 `
    --base roms/n64-systemtest.z64 --full roms/n64-systemtest-full.z64
```

Each suite is optional. The runner presses Start on frames 85–92 for
Accu64. It writes the IS-Viewer output to a log per ROM. To score an existing
log without rebuilding, use `python tests/run_roms.py --accu build/rom-tests/accu.log`.
The scorer writes a CSV for each complete run and exits with 0 for success,
1 for test failures, or 2 for an incomplete run or an unexpected format.

* Accu64 expects 1,318 unique entries with 247 default skips for 01878c9
  or 1,438 with 261 default skips for b1da532. The latter also checks
  the ROM's failure records against the batch. Unexpected skips count as
  errors. Observations are listed separately. Both timing statuses use
  inclusive bounds.
* Systembench expects 104 measurements. The best rating includes the ROM's
  unit-specific measurement tolerance. The other passing bands are below
  5%, 10% and 30% absolute error.
* The extended systemtest includes the 4,663 base tests plus 1,630 timing,
  13 cycle, and 5 CP0 hazard tests. Its total is 6,311.

### Accuracy regression checks

Compare results by test ID between runs. Keep the logs as well as the CSV
files since the logs contain individual timing samples and DMA cursors.

| Accu64 IDs | What to check |
| --- | --- |
| 380, 382, 384, 1402 | Retrace deadlines, SP sampling, and audio FIFO promotion |
| 1035, 1037, 1038 | DMEM contention, bank placement, and serial DMA across page boundaries |
| 1138, 1163, 1431 | CPU pixel reads before FullSync, terminal command ownership, and wrapped command lists |
| 1154, 1156, 1157, 1464 | Command fetch and raster progress during SP DMA and repeated texture loads |
| 1505, 1525, 1527 | Cache refill ordering and RI refresh timing during active polling |

After changing refill timing, also check the extended systemtest load-miss
cases with VI enabled and disabled. They exercise repeated replacements of
the same cache index, which can regress while sequential refills pass.

The contention costs are empirical. The CPU readback model retains up to
512 bytes of pre-draw color data for one compact triangle and estimates
row completion from its raster interval. Larger draws and overlapping
primitives do not have a complete history of pending pixel writes.

#include <cassert>
#include <cstdio>
#include <initializer_list>

#include "rsp_op.hpp"
#include "dpc_bridge.h"
#include "device/rcp/rsp/rsp_timing.h"

namespace RSP
{
short MFC0_count[32];
int SP_STATUS_TIMEOUT;
}

extern "C" void renderer_process_commands(void) {}

struct dma_notice { uint32_t address, bytes; unsigned count; };

static void record_notice(void* opaque, uint32_t address, uint32_t bytes)
{
    auto &notice = *static_cast<dma_notice*>(opaque);
    notice.address = address;
    notice.bytes = bytes;
    ++notice.count;
}

int main()
{
    assert(rsp_count_ticks(rsp_dma_transfer_cycles(8, 1), 0) == 7);
    assert(rsp_count_ticks(rsp_dma_transfer_cycles(4096, 256), 0) == 98310);
    const unsigned dma16_cycles = rsp_dma_transfer_cycles(16, 1);
    const unsigned first = rsp_count_ticks(dma16_cycles, 0);
    const unsigned carry = rsp_count_overhang(dma16_cycles, 0);
    assert(first == 8 && carry == 2);
    assert(first + rsp_count_ticks(dma16_cycles, carry) == 15);
    using namespace RSP;
    CPUState sp;
    uint32_t registers[16] = {}, irq = 0;
    uint32_t dmem[DMEM_WORDS] = {}, imem[IMEM_WORDS] = {};
    static uint32_t rdram[0x800000 / sizeof(uint32_t)];
    for (unsigned i = 0; i < 16; ++i) sp.cp0.cr[i] = registers + i;
    sp.cp0.irq = &irq;
    sp.dmem = dmem;
    sp.imem = imem;
    sp.rdram = rdram;
    dmem[0] = 0x12345678;

    const auto write = [&](uint32_t address, uint32_t length_register, unsigned expected, uint32_t cache = 0) {
        registers[CP0_REGISTER_DMA_DRAM] = address;
        registers[CP0_REGISTER_DMA_CACHE] = cache;
        sp.sr[1] = length_register;
        const uint32_t before = sp.cycles;
        assert(RSP_MTC0(&sp, CP0_REGISTER_DMA_WRITE_LENGTH, 1) == MODE_CONTINUE);
        assert(sp.cycles - before == expected);
        assert(rdram[address / 4] == (cache ? imem[0] : dmem[0]));
    };

    write(0x100, 7, 25);
    sp.cycles += 128;
    write(0x108, 7, 24);
    sp.cycles += 129;
    write(0x110, 7, 25);
    write(0x120, 7, 25);
    write(0x128, 255, 32);

    write(0x7e8, 7, 25);
    write(0x7f0, 31, 25); // The current block crosses a row.
    write(0x7f8, 7, 25);
    write(0x800, 7, 25);  // The address starts at a row boundary.
    write(0x808, 0x1007, 50); // A two-block request does not carry setup across requests.
    write(0x818, 7, 25);
    write(0x820, 7, 25, 0x1000); // Fetching from IMEM occupies its instruction port.
    write(0x828, 7, 25);

    // One setup for a strided read, which also ends the write sequence.
    registers[CP0_REGISTER_DMA_DRAM] = 0x100;
    registers[CP0_REGISTER_DMA_CACHE] = 0;
    sp.sr[1] = (8u << 20) | (1u << 12) | 15;
    const uint32_t before = sp.cycles;
    assert(RSP_MTC0(&sp, CP0_REGISTER_DMA_READ_LENGTH, 1) == MODE_CONTINUE);
    assert(sp.cycles - before == 12);
    assert(dmem[0] == rdram[0x100 / 4] && dmem[4] == rdram[0x118 / 4]);
    write(0x830, 7, 25);

    for (unsigned i = 0; i < 4; ++i) rdram[0x900 / 4 + i] = 0x12340000 + i;
    registers[CP0_REGISTER_DMA_DRAM] = 0x900;
    registers[CP0_REGISTER_DMA_CACHE] = 0x11f8;
    sp.sr[1] = 15;
    sp.dirty_blocks = 0;
    assert(RSP_MTC0(&sp, CP0_REGISTER_DMA_READ_LENGTH, 1) == MODE_CHECK_FLAGS);
    assert(sp.dirty_blocks == 7);
    for (unsigned i = 0; i < 4; ++i) assert(imem[0x1f8 / 4 + i] == 0x12340000 + i);

    registers[CP0_REGISTER_DMA_DRAM] = 0x900;
    registers[CP0_REGISTER_DMA_CACHE] = 0x1ff8;
    sp.dirty_blocks = 0;
    assert(RSP_MTC0(&sp, CP0_REGISTER_DMA_READ_LENGTH, 1) == MODE_CHECK_FLAGS);
    assert(sp.dirty_blocks == 0xc001);
    assert(imem[1022] == 0x12340000 && imem[1023] == 0x12340001);
    assert(imem[0] == 0x12340002 && imem[1] == 0x12340003);

    registers[CP0_REGISTER_DMA_DRAM] = 0x7ffff8;
    registers[CP0_REGISTER_DMA_CACHE] = 0x1ff8;
    assert(RSP_MTC0(&sp, CP0_REGISTER_DMA_WRITE_LENGTH, 1) == MODE_CONTINUE);
    assert(rdram[0x7ffff8 / 4] == 0x12340000 && rdram[0x7ffffc / 4] == 0x12340001);
    registers[CP0_REGISTER_DMA_DRAM] = 0x7ffff8;
    registers[CP0_REGISTER_DMA_CACHE] = 0x0ff8;
    sp.dirty_blocks = 0;
    assert(RSP_MTC0(&sp, CP0_REGISTER_DMA_READ_LENGTH, 1) == MODE_CONTINUE);
    assert(dmem[1022] == 0x12340000 && dmem[1023] == 0x12340001);
    assert(dmem[0] == 0 && dmem[1] == 0);

    dma_notice notice{};
    parallelRSPSetDmaCallbacks(&notice, record_notice, record_notice);
    for (unsigned op : {CP0_REGISTER_DMA_READ_LENGTH, CP0_REGISTER_DMA_WRITE_LENGTH}) {
        for (uint32_t address : {0x7ffff8u, 0x800000u, 0xfffff8u}) {
            notice = {};
            registers[CP0_REGISTER_DMA_DRAM] = address;
            registers[CP0_REGISTER_DMA_CACHE] = 0;
            assert(RSP_MTC0(&sp, op, 1) == MODE_CONTINUE);
            if (address == 0x800000) assert(notice.count == 0);
            else assert(notice.count == 1 && notice.bytes == 8 &&
                        notice.address == (address == 0x7ffff8 ? address : 0));
        }
    }
    parallelRSPSetRdramSize(0x400000);
    const unsigned edge = 0x3ffff8 / 4;
    rdram[edge] = 0x89abcdef;
    rdram[edge + 2] = 0x76543210;
    registers[CP0_REGISTER_DMA_DRAM] = 0x3ffff8;
    registers[CP0_REGISTER_DMA_CACHE] = 0;
    notice = {};
    assert(RSP_MTC0(&sp, CP0_REGISTER_DMA_READ_LENGTH, 1) == MODE_CONTINUE);
    assert(dmem[0] == 0x89abcdef && dmem[2] == 0);
    assert(notice.count == 1 && notice.address == 0x3ffff8 && notice.bytes == 8);
    dmem[2] = 0x11223344;
    registers[CP0_REGISTER_DMA_DRAM] = 0x3ffff8;
    registers[CP0_REGISTER_DMA_CACHE] = 0;
    assert(RSP_MTC0(&sp, CP0_REGISTER_DMA_WRITE_LENGTH, 1) == MODE_CONTINUE);
    assert(rdram[edge + 2] == 0x76543210);
    parallelRSPSetRdramSize(0x800000);
    parallelRSPSetDmaCallbacks(nullptr, nullptr, nullptr);

    struct scheduled_read {
        CPUState& sp;
        unsigned start = 0;
        unsigned end = 0;
        bool imem = false;
    } read{sp};
    parallelRSPSetDmaScheduler(&read,
        [](void* opaque, unsigned cycles) -> int {
            auto& request = *static_cast<scheduled_read*>(opaque);
            assert(cycles == request.end && cycles - request.start == 9);
            *request.sp.cp0.cr[CP0_REGISTER_DMA_BUSY] = 0;
            (request.imem ? request.sp.imem : request.sp.dmem)[0] = 0xabc01234;
            return request.imem;
        },
        [](void*, unsigned reg, uint32_t value) {
            assert(reg == CP0_REGISTER_DMA_READ_LENGTH && value == 7);
            return 0;
        },
        [](void* opaque, unsigned start, unsigned end) {
            auto& request = *static_cast<scheduled_read*>(opaque);
            request.start = start;
            request.end = end;
            *request.sp.cp0.cr[CP0_REGISTER_DMA_BUSY] = 1;
        });
    sp.cycle_limit = sp.cycles + 100;
    sp.sr[1] = 7;
    // The next instruction can access DMEM or execute the newly loaded IMEM.
    assert(RSP_MTC0(&sp, CP0_REGISTER_DMA_READ_LENGTH, 1) == MODE_CONTINUE);
    assert(dmem[0] == 0xabc01234 && !registers[CP0_REGISTER_DMA_BUSY]);
    read.imem = true;
    sp.dirty_blocks = 0;
    assert(RSP_MTC0(&sp, CP0_REGISTER_DMA_READ_LENGTH, 1) == MODE_CHECK_FLAGS);
    assert(imem[0] == 0xabc01234 && sp.dirty_blocks);
    parallelRSPSetDmaScheduler(nullptr, nullptr, nullptr, nullptr);
    std::puts("RSP DMA: clocks, strides, IMEM invalidation, SP wrap and RDRAM bounds passed.");
}

#include "ique.h"
#include "device.h"
#include "libretro_memory.h"
#include "main/util.h"
#include <string.h>

enum {
    IQUE_FLASH_RAM = 0x007c0000,
    IQUE_SRAM_RAM = IQUE_FLASH_RAM + FLASHRAM_SIZE,
    IQUE_EEPROM_RAM = IQUE_SRAM_RAM + SRAM_SIZE,
    IQUE_SAVE_PARAMS = 0x35c / 4,
    IQUE_PAK_SIZE_WORD = 0x384 / 4
};

static uint8_t *const save_data[IQUE_SAVE_COUNT] = {
    [IQUE_EEPROM] = saved_memory.eeprom,
    [IQUE_FLASH] = saved_memory.flashram,
    [IQUE_SRAM] = saved_memory.sram,
    [IQUE_PAK_1] = saved_memory.mempack + 0 * MEMPAK_SIZE,
    [IQUE_PAK_2] = saved_memory.mempack + 1 * MEMPAK_SIZE,
    [IQUE_PAK_3] = saved_memory.mempack + 2 * MEMPAK_SIZE,
    [IQUE_PAK_4] = saved_memory.mempack + 3 * MEMPAK_SIZE,
};

void ique_default_saves(struct ique_save_layout *layout, unsigned eeprom_size)
{
    *layout = (struct ique_save_layout){ .regions = {
        [IQUE_EEPROM] = { R4300_KSEG0 + IQUE_EEPROM_RAM, eeprom_size },
        [IQUE_FLASH] = { R4300_KSEG0 + IQUE_FLASH_RAM, FLASHRAM_SIZE },
        [IQUE_SRAM] = { R4300_KSEG0 + IQUE_SRAM_RAM, SRAM_SIZE },
    } };
}

void ique_boot(struct r4300_core *cpu, size_t rom_size, const struct ique_save_layout *layout)
{
    uint32_t *ram = cpu->rdram->dram;
    uint8_t *bytes = (uint8_t*)ram;
    const uint32_t offset = cpu->start_address - R4300_KSEG0;
    size_t size = rom_size - 0x1000;
    /* Provide the flat boot segment. The game's PI DMAs load later assets. */
    if (size > 0x100000) size = 0x100000;
    memcpy(bytes + offset, mem_base_u32(cpu->mem->base, MM_CART_ROM + 0x1000), size);

    /* The system app publishes libultra parameters before entering a game. */
    ram[0x300 / 4] = 1; /* NTSC */
    ram[0x308 / 4] = R4300_KSEG1 + MM_CART_ROM;
    ram[0x314 / 4] = 1;
    ram[0x318 / 4] = RDRAM_BASE_SIZE;
    r4300_regs(cpu)[29] = (int64_t)(int32_t)(R4300_KSEG0 + RDRAM_BASE_SIZE - 16);

    uint32_t *param = ram + IQUE_SAVE_PARAMS;
    ram[IQUE_PAK_SIZE_WORD] = 0;
    for (unsigned i = 0; i < IQUE_SAVE_COUNT; ++i) {
        const struct ique_save_region *region = &layout->regions[i];
        *param++ = region->address;
        if (i < IQUE_PAK_1) *param++ = region->size;
        else if (region->size) ram[IQUE_PAK_SIZE_WORD] = region->size;
        if (!region->size) continue;
        const uint32_t address = region->address - R4300_KSEG0;
        for (size_t byte = 0; byte < region->size; ++byte)
            bytes[(address + byte) ^ S8] = save_data[i][byte];
    }
}

void ique_sync_save(const struct r4300_core *cpu, const struct ique_save_layout *layout)
{
    const uint8_t *bytes = (const uint8_t*)cpu->rdram->dram;
    for (unsigned i = 0; i < IQUE_SAVE_COUNT; ++i) {
        const struct ique_save_region *region = &layout->regions[i];
        if (!region->size) continue;
        const uint32_t base = region->address - R4300_KSEG0;
        for (size_t byte = 0; byte < region->size; ++byte)
            save_data[i][byte] = bytes[(base + byte) ^ S8];

        /* Include dirty lines without changing guest cache state or timing. */
        for (unsigned line = 0; line < sizeof(cpu->dcache_tags) / sizeof(cpu->dcache_tags[0]); ++line) {
            const uint32_t tag = cpu->dcache_tags[line];
            if ((tag & 3) != 3) continue;
            const uint32_t address = (tag & 0x1ffff000) | ((line << 4) & 0xff0);
            if (address - base >= region->size) continue;
            const uint8_t *data = (const uint8_t*)cpu->dcache_words[line];
            for (unsigned byte = 0; byte < 16; ++byte)
                save_data[i][address - base + byte] = data[byte ^ S8];
        }
    }
}

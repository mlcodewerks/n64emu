#include "support.h"
#include "device/cart.h"
#include "device/memory.h"
#include "device/rcp/rcp.h"
#include "core/types.h"

unsigned int add_random_interrupt_time(struct r4300_core *cpu)
{
    (void)cpu;
    return 0;
}

static void check_large_cart(void)
{
    const size_t size = CART_ROM_LEGACY_SIZE + 8;
    uint32_t *rom = calloc(1, size);
    assert(rom);
    rom[0] = 0x8090a0b0;
    rom[CART_ROM_LEGACY_SIZE / 4 - 1] = 0x11223344;
    rom[CART_ROM_LEGACY_SIZE / 4] = 0x55667788;
    rom[CART_ROM_LEGACY_SIZE / 4 + 1] = 0x99aabbcc;
    struct pi_controller pi = {0};
    pi.regs[PI_BSD_DOM1_LAT_REG] = 0xff;
    pi.regs[PI_BSD_DOM1_PWD_REG] = 0xff;
    struct cart_rom cart;
    uint32_t value, dma[4];

    init_cart_rom(&cart, (uint8_t*)rom, size, NULL, &pi);
    read_cart_rom(&cart, 0x14000000, &value);
    assert(value == 0x55667788);
    read_cart_rom(&cart, 0x14000008, &value);
    assert(value == 0);
    cart_rom_dma_write(&cart, (uint8_t*)dma, 0, 0x13fffffc, sizeof(dma), 0);
    assert(dma[0] == 0x11223344 && dma[1] == 0x55667788);
    assert(dma[2] == 0x99aabbcc && dma[3] == 0);

    init_cart_rom(&cart, (uint8_t*)rom, CART_ROM_LEGACY_SIZE, NULL, &pi);
    read_cart_rom(&cart, 0x14000000, &value);
    assert(value == 0x8090a0b0);
    cart_rom_dma_write(&cart, (uint8_t*)dma, 0, 0x14000000, 4, 0);
    assert(dma[0] == 0x8090a0b0);

    /* A read consumes the pending word only once and reports a conflict. */
    pi.regs[PI_STATUS_REG] = PI_STATUS_IO_BUSY;
    cart.last_write = 0x12345678;
    read_cart_rom(&cart, 0x10000000, &value);
    assert(value == 0x12345678 && pi.regs[PI_STATUS_REG] == PI_STATUS_ERROR);
    read_cart_rom(&cart, 0x10000000, &value);
    assert(value == rom[0]);
    free(rom);
}

int main(void)
{
    unit_headless();
    check_large_cart();
    uint8_t bytes[FLASHRAM_SIZE],ram[256],out[16],pattern[8]={0x12,0x34,0x56,0x78,0x9a,0xbc,0xde,0xf0};
    unsigned cases=0;
    for(unsigned large=0;large<2;++large){
        struct test_storage s={bytes,large?2048:512,0,0,0};struct eeprom e;
        memset(bytes,0xcc,sizeof(bytes));init_eeprom(&e,large?JDT_EEPROM_16K:JDT_EEPROM_4K,&s,&test_storage_api);
        uint8_t ack=0xff;unsigned block=s.length/8-1;eeprom_write_block(&e,block,pattern,&ack);
        assert(ack==0 && s.saves==1 && s.start==s.length-8 && s.saved==8);
        memset(out,0,sizeof(out));eeprom_read_block(&e,block,out);assert(!memcmp(out,pattern,8));
        assert(bytes[s.length]==0xcc);++cases;
        if(!large){ack=0xaa;eeprom_write_block(&e,64,pattern,&ack);assert(s.saves==1 && bytes[512]==0xcc);++cases;}
    }
    struct test_storage s={bytes,sizeof(bytes),0,0,0};struct flashram f;
    format_flashram(bytes);init_flashram(&f,MX29L0000_ID,&s,&test_storage_api);poweron_flashram(&f);
    for(unsigned i=0;i<128;++i)ram[i^S8]=(uint8_t)(i*3+7);
    write_flashram(&f,0x08010000,0xb4000000,UINT32_MAX);
    flashram_dma_read(&f,ram,0,0x08000000,128);assert(s.saves==0 && bytes[384]==0xff);
    write_flashram(&f,0x08010000,0xa5000003,UINT32_MAX);
    assert(s.saves==1 && s.start==384 && s.saved==128 && (f.status&4));
    for(unsigned i=0;i<128;++i)assert(bytes[(384+i)^S8]==(uint8_t)(i*3+7));
    assert(bytes[383]==0xff && bytes[512]==0xff);++cases;
    write_flashram(&f,0x08010000,0xe1000000,UINT32_MAX);uint32_t value;
    flashram_dma_write(&f,ram,0,0x08000000,8,0);
    assert(((uint32_t*)ram)[0]==FLASHRAM_TYPE_ID && ((uint32_t*)ram)[1]==MX29L0000_ID);++cases;
    memset(bytes,0,sizeof(bytes));write_flashram(&f,0x08010000,0x4b000080,UINT32_MAX);
    write_flashram(&f,0x08010000,0x78000000,UINT32_MAX);
    assert(s.start==16384 && s.saved==16384 && (f.status&8));
    for(unsigned i=0;i<sizeof(bytes);++i)assert(bytes[i]==(i>=16384 && i<32768?0xff:0));++cases;
    struct sram sr;s.length=SRAM_SIZE;s.saves=0;memset(bytes,0,SRAM_SIZE);init_sram(&sr,&s,&test_storage_api);
    write_sram(&sr,0x08000004,0x12345678,UINT32_MAX);write_sram(&sr,0x08000004,0xabcd0000,0xffff0000);
    read_sram(&sr,0x08000004,&value);assert(value==0xabcd5678 && s.saves==2);++cases;
    for (unsigned i = 0; i < 8; ++i) ram[i ^ S8] = (uint8_t)(i + 1);
    sram_dma_read(&sr, ram, 0, 0x08007ffc, 8);
    assert(s.saves == 4 && s.start == 0 && s.saved == 4);
    sram_dma_write(&sr, out, 0, 0x08007ffc, 8, 0);
    assert(memcmp(out, ram, 8) == 0);
    write_flashram(&f, 0x08010000, 0xf0000000, UINT32_MAX);
    s.length = FLASHRAM_SIZE;
    bytes[(FLASHRAM_SIZE - 2) ^ S8] = 11;
    bytes[(FLASHRAM_SIZE - 1) ^ S8] = 22;
    flashram_dma_write(&f, out, 0, 0x0800ffff, 8, 0);
    assert(out[0 ^ S8] == 11 && out[1 ^ S8] == 22 && out[2 ^ S8] == 0 && out[7 ^ S8] == 0);
    flashram_dma_write(&f, out, 0, 0x0800fffe, 8, 2);
    assert(out[0 ^ S8] == 11 && out[1 ^ S8] == 22 && out[7 ^ S8] == 0);
    printf("Cartridge saves: %u EEPROM/FlashRAM/SRAM boundary and persistence cases passed.\n",cases);
    puts("Cartridge ROM: CPU reads, PI DMA, end of image and 64 MiB mirroring passed.");
    return 0;
}

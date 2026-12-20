/* Replay landmarks for the NTSC-U Jungle Japes intro route. */
enum {
 DK64_MAP = 0x76a0a8, DK64_PLAYER = 0x7fbb4c,
 DK64_POSITION = 0x7c, DK64_ACTION = 0x154,
 DK64_JUNGLE_JAPES = 7, DK64_WALK = 0x0d, DK64_VINE_GRAB = 0x57,
 DK64_EEPROM_SIZE = 2048
};

static unsigned dk64_vines_grabbed;

static uint32_t dk64_ram_word(const uint8_t *ram, unsigned address)
{
 uint32_t word;
 memcpy(&word, ram + address, sizeof(word));
 return word;
}

static bool dk64_crossed_vines(const uint8_t *ram, size_t size, unsigned field)
{
 static const float vine_x[][2] = {{1690, 1790}, {1570, 1650}, {1450, 1530}};
 if (!ram || size < DK64_PLAYER + sizeof(uint32_t) ||
     dk64_ram_word(ram, DK64_MAP) != DK64_JUNGLE_JAPES) return false;

 const uint32_t player = dk64_ram_word(ram, DK64_PLAYER);
 const unsigned address = player & 0x7fffff;
 if ((player & 0xff800000u) != 0x80000000u ||
     address > size - DK64_ACTION - sizeof(uint32_t)) return false;

 float position[3];
 memcpy(position, ram + address + DK64_POSITION, sizeof(position));
 const unsigned action = dk64_ram_word(ram, address + DK64_ACTION) >> 24;
 if (!(position[2] >= 2070 && position[2] <= 2120)) return false;

 const unsigned vine_count = sizeof(vine_x) / sizeof(vine_x[0]);
 if (dk64_vines_grabbed < vine_count) {
  const float *bounds = vine_x[dk64_vines_grabbed];
  if (action == DK64_VINE_GRAB && position[0] >= bounds[0] && position[0] <= bounds[1]) {
   ++dk64_vines_grabbed;
   printf("DK64 vine %u grabbed at field %u\n", dk64_vines_grabbed, field);
  }
  return false;
 }

 if (action != DK64_WALK || !(position[0] < 1380 && position[1] >= 515)) return false;
 printf("DK64 far bank at field %u (%.1f, %.1f, %.1f)\n",
        field, position[0], position[1], position[2]);
 return true;
}

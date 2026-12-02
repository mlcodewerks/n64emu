#ifndef N64EMU_MAIN_ALECK64_ROM_H
#define N64EMU_MAIN_ALECK64_ROM_H

#include <stddef.h>
#include "device/aleck64.h"

struct ique_load_context;

enum aleck64_game aleck64_identify_rom(const uint8_t *rom, size_t size, const char **incomplete_set);
bool rom_has_extension(const char *path, const char *ext);
bool rom_is_archive(const void *data, size_t size);
const char *rom_archive_separator(const char *path);
bool load_rom_archive(const void *data, size_t size, const char *path, uint8_t **rom,
                      size_t *rom_size, enum aleck64_game *game, bool *ique_app,
                      struct ique_load_context *ique);

#endif

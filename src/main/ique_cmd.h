#ifndef N64EMU_IQUE_CMD_H
#define N64EMU_IQUE_CMD_H

#include <stdbool.h>
#include <stddef.h>
#include "device/ique.h"

/* Resolve a .cmd/.app pair. owned is freed by the caller, including on error. */
bool ique_load_content(const char *path, const char *system_dir, const char *key_directory, const void **data,
                       size_t *size, void **owned, struct ique_save_layout *saves,
                       bool *has_cmd);

#endif

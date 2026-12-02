#ifndef N64EMU_IQUE_CMD_H
#define N64EMU_IQUE_CMD_H

#include <stdbool.h>
#include <stddef.h>
#include "device/ique.h"

enum { IQUE_CMD_SIZE = 0x29ac };

struct ique_cmd {
    uint8_t bytes[IQUE_CMD_SIZE];
    uint32_t id;
    size_t app_size;
    struct ique_save_layout saves;
};

struct ique_load_context {
    const char *system_dir;
    const char *key_directory;
    struct ique_save_layout saves;
    bool has_cmd;
};

bool ique_parse_cmd(struct ique_cmd *cmd);
bool ique_app_size_matches(const struct ique_cmd *cmd, size_t size);
bool ique_decode_app(const struct ique_cmd *cmd, const char *path, const char *cmd_name,
                    const void **data, size_t *size, void **owned, struct ique_load_context *ique);

/* Resolve a .cmd/.app pair. owned is freed by the caller, including on error. */
bool ique_load_content(const char *path, const void **data, size_t *size, void **owned,
                       struct ique_load_context *ique);

#endif

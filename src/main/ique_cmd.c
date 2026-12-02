#include "ique_cmd.h"
#include "aleck64_rom.h"
#include "core/file.h"
#include "core/log.h"
#include "device/memory.h"
#include "libretro_memory.h"
#include "sha1/sha1.h"
#include "tiny-aes-c/aes.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IQUE_KEYS_FILENAME "n64emu_iquekeys.txt"

enum {
    CMD_APP_SIZE = 0x280c,
    CMD_FLAGS = 0x2810,
    CMD_KEY_IV = 0x2814,
    CMD_SHA1 = 0x2824,
    CMD_APP_IV = 0x2838,
    CMD_ID = 0x2898,
    CMD_ENCRYPTED_KEY = 0x289c,
    AES_BYTES = AES_BLOCKLEN,
    SHA1_BYTES = 20
};

_Static_assert(AES_KEYLEN == 16, "iQue keys use AES-128");

static uint32_t read_word(const uint8_t *data)
{
    return (uint32_t)data[0] << 24 | (uint32_t)data[1] << 16 |
           (uint32_t)data[2] << 8 | (uint32_t)data[3];
}

static bool read_saves(const uint8_t *cmd, struct ique_save_layout *layout)
{
    static const unsigned address_offsets[] = { 0, 8, 0x10, 0x18, 0x1c, 0x20, 0x24 };
    static const unsigned capacities[] = {
        EEPROM_MAX_SIZE, FLASHRAM_SIZE, SRAM_SIZE, MEMPAK_SIZE, MEMPAK_SIZE, MEMPAK_SIZE, MEMPAK_SIZE
    };
    for (unsigned i = 0; i < IQUE_SAVE_COUNT; ++i) {
        const unsigned offset = address_offsets[i];
        const uint32_t address = read_word(cmd + offset);
        const uint32_t size = read_word(cmd + (i < IQUE_PAK_1 ? offset + 4 : 0x28));
        struct ique_save_region *region = &layout->regions[i];
        *region = (struct ique_save_region){0};
        if (!address && (!size || i >= IQUE_PAK_1)) continue;
        if ((size != capacities[i] && !(i == IQUE_EEPROM && size == 0x200)) ||
            (address & 15) || address < 0x80400000u || address > 0x80800000u - size)
            return false;
        for (unsigned j = 0; j < i; ++j) {
            const struct ique_save_region *other = &layout->regions[j];
            if (other->size && address < other->address + other->size && other->address < address + size)
                return false;
        }
        *region = (struct ique_save_region){ address, size };
    }
    return true;
}

static bool matches_hash(const void *data, size_t size, const uint8_t expected[SHA1_BYTES])
{
    SHA1_CTX sha1;
    uint8_t hash[SHA1_BYTES];
    SHA1Init(&sha1);
    SHA1Update(&sha1, data, (uint32_t)size); /* CMD bounds app size below 256 MiB. */
    SHA1Final(hash, &sha1);
    return memcmp(hash, expected, sizeof(hash)) == 0;
}

static void clear_secret(void *data, size_t size)
{
    volatile uint8_t *bytes = data;
    for (size_t i = 0; i < size; ++i) bytes[i] = 0;
}

static bool decrypt(const uint8_t key[AES_BYTES], const uint8_t iv[AES_BYTES],
                    const void *input, void *output, size_t size)
{
    if (size % AES_BYTES) return false;
    if (input != output) memcpy(output, input, size);

    struct AES_ctx aes;
    AES_init_ctx_iv(&aes, key, iv);
    AES_CBC_decrypt_buffer(&aes, output, size);
    clear_secret(&aes, sizeof(aes));
    return true;
}

static size_t directory_length(const char *path, size_t end)
{
    size_t length = 0;
    for (size_t i = 0; i < end; ++i)
        if (path[i] == '/' || path[i] == '\\') length = i + 1;
    return length;
}

static core_file *open_related(const char *path, size_t prefix, const char *suffix)
{
    const size_t suffix_length = strlen(suffix);
    if (prefix > SIZE_MAX - suffix_length - 1) return NULL;
    char *related = malloc(prefix + suffix_length + 1);
    if (!related) return NULL;
    memcpy(related, path, prefix);
    memcpy(related + prefix, suffix, suffix_length + 1);
    core_file *file = core_file_open(related, "rb");
    free(related);
    return file;
}

static core_file *open_content_id(const char *path, size_t directory, uint32_t id, const char *suffix)
{
    char name[32];
    snprintf(name, sizeof(name), "%08" PRIX32 "%s", id, suffix);
    core_file *file = open_related(path, directory, name);
    if (!file) {
        snprintf(name, sizeof(name), "%08" PRIx32 "%s", id, suffix);
        file = open_related(path, directory, name);
    }
    return file;
}

static bool read_exact_file(core_file *file, void *data, size_t size)
{
    if (!file) return false;
    bool ok = core_file_size(file) == (int64_t)size && core_file_read_exact(file, data, size);
    core_file_close(file);
    return ok;
}

static int hex_digit(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool read_hex(const char *text, uint8_t *data, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        const int high = hex_digit(*text++);
        if (high < 0) return false;
        const int low = hex_digit(*text++);
        if (low < 0) return false;
        data[i] = (uint8_t)(high * 16 + low);
    }
    return true;
}

static const char *skip_space(const char *text)
{
    while (isspace((unsigned char)*text)) ++text;
    return text;
}

static bool is_cmd_suffix(const char *text)
{
    return text[0] == '.' && tolower((unsigned char)text[1]) == 'c' &&
        tolower((unsigned char)text[2]) == 'm' && tolower((unsigned char)text[3]) == 'd';
}

enum ique_key_result { IQUE_KEY_MISSING, IQUE_KEY_FOUND, IQUE_KEY_INVALID };

/* A null content ID selects the common key entry. */
static enum ique_key_result lookup_key(const char *system_dir, const uint32_t *id, uint8_t key[AES_BYTES])
{
    core_file *file = open_related(system_dir, strlen(system_dir), "/" IQUE_KEYS_FILENAME);
    if (!file) return IQUE_KEY_MISSING;

    enum ique_key_result result = IQUE_KEY_MISSING;
    char line[256];
    bool first_line = true;
    while (core_file_gets(line, sizeof(line), file)) {
        const char *text = line;
        if (first_line && strncmp(text, "\xef\xbb\xbf", 3) == 0) text += 3;
        first_line = false;
        if (!strchr(text, '\n')) {
            int c = core_file_getc(file);
            if (c != EOF && c != '\n') {
                do { c = core_file_getc(file); } while (c != EOF && c != '\n');
                continue;
            }
        }
        text = skip_space(text);
        if (id) {
            uint8_t id_bytes[4];
            if (!read_hex(text, id_bytes, sizeof(id_bytes)) || read_word(id_bytes) != *id) continue;
            text += 8;
            if (is_cmd_suffix(text)) text += 4;
        } else {
            if (strncmp(text, "common", 6) != 0) continue;
            text += 6;
        }
        if (*text && *text != '=' && *text != '#' && !isspace((unsigned char)*text))
            continue;
        text = skip_space(text);
        if (*text == '=') text = skip_space(text + 1);
        if (result == IQUE_KEY_FOUND || !read_hex(text, key, AES_BYTES)) {
            result = IQUE_KEY_INVALID;
            break;
        }
        const char *end = skip_space(text + AES_BYTES * 2);
        if (*end && *end != '#') {
            result = IQUE_KEY_INVALID;
            break;
        }
        result = IQUE_KEY_FOUND;
    }
    clear_secret(line, sizeof(line));
    core_file_close(file);
    return result;
}

static enum ique_key_result lookup_listed_key(const char *system_dir, const char *key_directory,
                                             const uint32_t *id, uint8_t key[AES_BYTES])
{
    if (key_directory && *key_directory) {
        enum ique_key_result result = lookup_key(key_directory, id, key);
        if (result != IQUE_KEY_MISSING) return result;
    }
    return lookup_key(system_dir, id, key);
}

static bool load_title_key(const char *path, const char *cmd_name, const struct ique_load_context *ique,
                           const struct ique_cmd *cmd,
                           uint8_t title_key[AES_BYTES])
{
    const uint32_t id = cmd->id;
    core_file *file = NULL;
    if (path && *path) {
        const char *separator = rom_archive_separator(path);
        const size_t end = separator ? (size_t)(separator - path) : strlen(path);
        const size_t directory = directory_length(path, end);
        size_t stem = end;
        while (stem > directory && path[stem - 1] != '.') --stem;
        if (stem > directory) file = open_related(path, stem - 1, ".key");
        if (!file) file = open_content_id(path, directory, id, "_title_key.bin");
    }
    if (file) {
        if (read_exact_file(file, title_key, AES_BYTES)) return true;
        core_log(CORE_LOG_ERROR, "iQue title key file must contain exactly 16 bytes.");
        return false;
    }

    uint32_t lookup_id = id;
    enum ique_key_result listed = lookup_listed_key(ique->system_dir, ique->key_directory, &lookup_id, title_key);
    if (listed == IQUE_KEY_MISSING && cmd_name) {
        uint8_t filename_id[4];
        if (strlen(cmd_name) == 12 && read_hex(cmd_name, filename_id, sizeof(filename_id))) {
            lookup_id = read_word(filename_id);
            if (lookup_id != id)
                listed = lookup_listed_key(ique->system_dir, ique->key_directory, &lookup_id, title_key);
        }
    }
    if (listed == IQUE_KEY_FOUND) return true;
    if (listed == IQUE_KEY_INVALID) {
        core_log(CORE_LOG_ERROR, "Invalid or duplicate title key in " IQUE_KEYS_FILENAME
                 " for content %08" PRIX32 ".", lookup_id);
        return false;
    }

    uint8_t common_key[AES_BYTES];
    listed = lookup_listed_key(ique->system_dir, ique->key_directory, NULL, common_key);
    bool ok = listed == IQUE_KEY_FOUND;
    if (listed == IQUE_KEY_MISSING)
        ok = read_exact_file(open_related(ique->system_dir, strlen(ique->system_dir), "/ique_common_key.bin"),
                             common_key, AES_BYTES);
    if (ok)
        ok = decrypt(common_key, cmd->bytes + CMD_KEY_IV, cmd->bytes + CMD_ENCRYPTED_KEY, title_key, AES_BYTES);
    else if (listed == IQUE_KEY_INVALID)
        core_log(CORE_LOG_ERROR, "Invalid or duplicate common key in " IQUE_KEYS_FILENAME ".");
    else
        core_log(CORE_LOG_ERROR, "No key for iQue content %08" PRIX32
                 ". Add a title key or a common entry to " IQUE_KEYS_FILENAME ".", id);
    clear_secret(common_key, sizeof(common_key));
    return ok;
}

bool ique_parse_cmd(struct ique_cmd *cmd)
{
    if (read_word(cmd->bytes + CMD_FLAGS) & 1) return false;
    cmd->id = read_word(cmd->bytes + CMD_ID);
    cmd->app_size = read_word(cmd->bytes + CMD_APP_SIZE);
    return cmd->app_size > 0x1000 && !(cmd->app_size & 3) && cmd->app_size <= CART_ROM_MAX_SIZE + 0x20 &&
        read_saves(cmd->bytes, &cmd->saves);
}

static size_t padded_app_size(const struct ique_cmd *cmd)
{
    return (cmd->app_size + AES_BYTES - 1) & ~(size_t)(AES_BYTES - 1);
}

bool ique_app_size_matches(const struct ique_cmd *cmd, size_t size)
{
    return size == cmd->app_size || size == padded_app_size(cmd);
}

bool ique_decode_app(const struct ique_cmd *cmd, const char *path, const char *cmd_name,
                    const void **data, size_t *size, void **owned, struct ique_load_context *ique)
{
    if (!*data || !ique_app_size_matches(cmd, *size)) {
        core_log(CORE_LOG_ERROR, "iQue .app size does not match the .cmd.");
        return false;
    }
    if (!matches_hash(*data, cmd->app_size, cmd->bytes + CMD_SHA1)) {
        if (*size != padded_app_size(cmd)) {
            core_log(CORE_LOG_ERROR, "Encrypted iQue .app must contain complete AES blocks.");
            return false;
        }
        uint8_t key[AES_BYTES];
        if (!load_title_key(path, cmd_name, ique, cmd, key)) {
            clear_secret(key, sizeof(key));
            return false;
        }
        void *plaintext = *owned ? *owned : malloc(*size);
        const bool ok = plaintext && decrypt(key, cmd->bytes + CMD_APP_IV, *data, plaintext, *size);
        clear_secret(key, sizeof(key));
        *owned = plaintext;
        *data = plaintext;
        if (!ok || !matches_hash(plaintext, cmd->app_size, cmd->bytes + CMD_SHA1)) {
            core_log(CORE_LOG_ERROR, "iQue .app decryption failed SHA-1 verification. Check the app, .cmd and key.");
            return false;
        }
    }
    *size = cmd->app_size;
    ique->saves = cmd->saves;
    ique->has_cmd = true;
    return true;
}

static core_file *open_app(const char *path, size_t stem, size_t directory, uint32_t id)
{
    core_file *file = open_related(path, stem, ".app");
    if (!file) file = open_related(path, stem, ".APP");
    if (!file) file = open_content_id(path, directory, id, ".app");
    if (!file) file = open_content_id(path, directory, id, ".APP");
    if (!file && stem > directory) file = open_related(path, stem, "");
    if (!file) file = open_content_id(path, directory, id, "");
    if (!file) {
        char name[16];
        snprintf(name, sizeof(name), "%" PRIu32, id);
        file = open_related(path, directory, name);
    }
    return file;
}

bool ique_load_content(const char *path, const void **data, size_t *size, void **owned,
                       struct ique_load_context *ique)
{
    const bool open_cmd = rom_has_extension(path, ".cmd");
    if (!open_cmd && !rom_has_extension(path, ".app")) return true;

    struct ique_cmd cmd;
    const size_t stem = strlen(path) - 4;
    const size_t directory = directory_length(path, stem);
    bool read_cmd;
    if (open_cmd && *data) {
        read_cmd = *size == sizeof(cmd.bytes);
        if (read_cmd) memcpy(cmd.bytes, *data, sizeof(cmd.bytes));
    } else {
        core_file *file = open_cmd ? core_file_open(path, "rb") : open_related(path, stem, ".cmd");
        if (!open_cmd && !file) file = open_related(path, stem, ".CMD");
        if (!open_cmd && !file) return true;
        read_cmd = read_exact_file(file, cmd.bytes, sizeof(cmd.bytes));
    }
    if (!read_cmd) {
        core_log(CORE_LOG_ERROR, "Invalid iQue game .cmd. Expected a 0x29ac-byte game metadata file.");
        return false;
    }
    if (!ique_parse_cmd(&cmd)) {
        core_log(CORE_LOG_ERROR, "iQue .cmd contains an invalid game description, size or save layout.");
        return false;
    }
    if (open_cmd) {
        core_file *file = open_app(path, stem, directory, cmd.id);
        if (!file) {
            core_log(CORE_LOG_ERROR, "No matching iQue game payload found beside the .cmd.");
            return false;
        }
        const int64_t length = core_file_size(file);
        if (length < 0 || (uint64_t)length > SIZE_MAX || !ique_app_size_matches(&cmd, (size_t)length)) {
            core_file_close(file);
            core_log(CORE_LOG_ERROR, "iQue .app size does not match the .cmd.");
            return false;
        }
        *owned = malloc((size_t)length);
        bool ok = *owned && core_file_read_exact(file, *owned, (size_t)length);
        core_file_close(file);
        if (!ok) return false;
        *data = *owned;
        *size = (size_t)length;
    }
    return ique_decode_app(&cmd, path, path + directory, data, size, owned, ique);
}

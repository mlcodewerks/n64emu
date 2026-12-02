#include "aleck64_rom.h"
#include "core/log.h"
#include "device/memory.h"
#include "ique_cmd.h"
#include "lzma-sdk/7z.h"
#include "lzma-sdk/7zCrc.h"
#include "miniz/miniz.h"
#include "rom.h"
#include <ctype.h>
#include <encodings/crc32.h>
#include <encodings/utf.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Program ROM regions from MAME's Nintendo/SETA driver. CRCs are for the
 * original 16-bit-swapped chips (ROM_LOAD16_WORD_SWAP in aleck64.cpp).
 * The other regions in these sets do not appear on the E92 cartridge bus. */
static const struct aleck64_rom_set {
    const char *name;
    enum aleck64_game game;
    size_t first_size;
    uint32_t first_crc;
    uint32_t second_crc; /* optional second chip, same size as the first */
    uint32_t header_crc1, header_crc2;
    const char *chips[2];
} rom_sets[] = {
    { "11beat",   ALECK64_ELEVEN_BEAT,    0x0800000, 0x02faa8a7, 0,          0xc8141d35, 0x4f631668, {"nus-zhaj.u3"} },
    { "starsldr", ALECK64_STAR_SOLDIER,   0x0c00000, 0xa4edac93, 0,          0x4fee467a, 0x86ea116c, {"nus-zhbj-0.u3"} },
    { "vivdolls", ALECK64_VIVID_DOLLS,    0x0800000, 0xf3220e29, 0,          0xbd188617, 0x80a547e4, {"nus-zsaj-0.u3"} },
    { "mayjin3",  ALECK64_MAYJINSEN,      0x0800000, 0x52a37340, 0,          0x4d6c646b, 0xb98aeeb5, {"nus-zscj-0.u3"} },
    { "twrshaft", ALECK64_TOWER_SHAFT,    0x1000000, 0x904a91a7, 0,          0xbc535ccd, 0x62de9215, {"ua3012-all02.u3"} },
    { "doncdoon", ALECK64_DONCHAN,        0x1000000, 0xf362fa82, 0x47c56387, 0xda2fccdf, 0xab7aa3a6, {"ua3003-all01.u3", "ua3003-alh01.u4"} },
    { "kurufev",  ALECK64_KURUKURU,       0x1000000, 0x00db4dbc, 0xc96bc7c0, 0xa719e33c, 0x2af6d3d9, {"ua3088-all01.u3", "ua3088-alh04.u4"} },
    { "hipai",    ALECK64_HI_PAI,         0x1000000, 0xeb4b96d0, 0xb8e35ddf, 0xb921fcdf, 0xf7df8d9b, {"ua2011-all02.u3", "ua2011-alh02.u4"} },
    { "hipai2",   ALECK64_HI_PAI_2,       0x1000000, 0x88b83e93, 0x4f79fa94, 0x2fa70ca1, 0xd4ee5a59, {"ua3029-all01.u3", "ua3029-alh01.u4"} },
    { "srmvs",    ALECK64_MAHJONG_VS,     0x2000000, 0xdd7dd81f, 0,          0xe49f338c, 0x94de50ff, {"nus-zsej-1.u2"} },
    { "srmvsa",   ALECK64_MAHJONG_VS,     0x2000000, 0x44f40102, 0,          0x0ba69e6c, 0x2f3e6d8d, {"nus-zsej-0.u2"} },
    { "mtetrisc", ALECK64_MAGICAL_TETRIS, 0x1000000, 0xc9de64db, 0,          0xe6fcb468, 0xcfac7528, {"nus-zcaj.u4"} },
};
enum { ROM_SET_COUNT = sizeof(rom_sets) / sizeof(rom_sets[0]) };

static uint32_t read_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t chip_crc(const uint8_t *big_endian, size_t size)
{
    uint8_t swapped[4096];
    uint32_t crc = 0;
    for (size_t offset = 0; offset < size; offset += sizeof(swapped)) {
        for (size_t i = 0; i < sizeof(swapped); ++i)
            swapped[i] = big_endian[offset + (i ^ 1u)];
        crc = encoding_crc32(crc, swapped, sizeof(swapped));
    }
    return crc;
}

enum aleck64_game aleck64_identify_rom(const uint8_t *rom, size_t size, const char **incomplete_set)
{
    if (size < 0x1000) return ALECK64_NONE;
    const uint32_t crc1 = read_be32(rom + 0x10), crc2 = read_be32(rom + 0x14);
    for (unsigned i = 0; i < ROM_SET_COUNT; ++i) {
        const struct aleck64_rom_set *set = &rom_sets[i];
        if (crc1 != set->header_crc1 || crc2 != set->header_crc2) continue;
        if (size < set->first_size * (set->second_crc ? 2 : 1)) {
            *incomplete_set = set->name;
            return ALECK64_NONE;
        }
        return set->game;
    }
    if (size != 0x0800000 && size != 0x0c00000 && size != 0x1000000 && size != 0x2000000)
        return ALECK64_NONE;

    /* The 5101 also appears in console conversions. Check the chip bytes
     * as a fallback when the ROM header does not have a known checksum pair. */
    if (rom[0x3b] != 'Z') {
        uint64_t ipl3_sum = 0;
        for (size_t i = 0x40; i < 0x1000; i += 4)
            ipl3_sum += (uint32_t)rom[i] << 24 | (uint32_t)rom[i + 1] << 16 |
                        (uint32_t)rom[i + 2] << 8 | rom[i + 3];
        if (ipl3_sum != UINT64_C(0xa5f80bf620)) return ALECK64_NONE;
    }

    const size_t prefix_size = size == 0x2000000 ? 0x1000000 : size;
    const uint32_t prefix_crc = chip_crc(rom, prefix_size);
    const uint32_t full_crc = size == prefix_size ? prefix_crc : chip_crc(rom, size);
    for (unsigned i = 0; i < ROM_SET_COUNT; ++i) {
        const struct aleck64_rom_set *set = &rom_sets[i];
        if (set->second_crc) {
            if (size == set->first_size * 2 && prefix_crc == set->first_crc &&
                chip_crc(rom + set->first_size, set->first_size) == set->second_crc)
                return set->game;
        } else if (size == set->first_size && full_crc == set->first_crc) {
            return set->game;
        }
    }
    return ALECK64_NONE;
}

bool rom_has_extension(const char *path, const char *ext)
{
    const char *suffix = path ? strrchr(path, '.') : NULL;
    if (!suffix) return false;
    while (*suffix && *ext) {
        char c = *suffix++;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != *ext++) return false;
    }
    return !*suffix && !*ext;
}

static bool path_equal(const char *a, const char *b, size_t length)
{
    for (size_t i = 0; i < length; ++i)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    return true;
}

const char *rom_archive_separator(const char *path)
{
    if (!path) return NULL;
    for (const char *hash = strchr(path, '#'); hash; hash = strchr(hash + 1, '#')) {
        const size_t length = (size_t)(hash - path);
        if (hash[1] && ((length > 4 && path_equal(hash - 4, ".zip", 4)) ||
                        (length > 3 && path_equal(hash - 3, ".7z", 3))))
            return hash;
    }
    return NULL;
}

enum archive_format { ARCHIVE_NONE, ARCHIVE_ZIP, ARCHIVE_7Z };

static enum archive_format archive_format(const void *data, size_t size)
{
    if (size >= 4 && (!memcmp(data, "PK\003\004", 4) || !memcmp(data, "PK\005\006", 4)))
        return ARCHIVE_ZIP;
    if (size >= k7zSignatureSize && !memcmp(data, k7zSignature, k7zSignatureSize)) return ARCHIVE_7Z;
    return ARCHIVE_NONE;
}

bool rom_is_archive(const void *data, size_t size)
{
    return data && archive_format(data, size) != ARCHIVE_NONE;
}

struct archive_stream {
    ILookInStream stream;
    const uint8_t *data;
    size_t size, position;
};

static SRes archive_look(ILookInStreamPtr stream, const void **data, size_t *size)
{
    const struct archive_stream *source = (const struct archive_stream *)stream;
    const size_t remaining = source->size - source->position;
    if (*size > remaining) *size = remaining;
    *data = source->data + source->position;
    return SZ_OK;
}

static SRes archive_skip(ILookInStreamPtr stream, size_t size)
{
    struct archive_stream *source = (struct archive_stream *)stream;
    if (size > source->size - source->position) return SZ_ERROR_INPUT_EOF;
    source->position += size;
    return SZ_OK;
}

static SRes archive_read(ILookInStreamPtr stream, void *data, size_t *size)
{
    const void *bytes;
    archive_look(stream, &bytes, size);
    if (*size) memcpy(data, bytes, *size);
    return archive_skip(stream, *size);
}

static SRes archive_seek(ILookInStreamPtr stream, Int64 *position, ESzSeek origin)
{
    struct archive_stream *source = (struct archive_stream *)stream;
    const Int64 size = (Int64)source->size;
    Int64 base = 0;
    switch (origin) {
    case SZ_SEEK_SET: break;
    case SZ_SEEK_CUR: base = (Int64)source->position; break;
    case SZ_SEEK_END: base = size; break;
    default: return SZ_ERROR_FAIL;
    }
    if (*position < -base || *position > size - base) return SZ_ERROR_INPUT_EOF;
    *position += base;
    source->position = (size_t)*position;
    return SZ_OK;
}

static void *archive_alloc(ISzAllocPtr allocator, size_t size)
{
    (void)allocator;
    /* Bound both metadata allocations and the decoded size of a solid block. */
    return size <= 2u * CART_ROM_MAX_SIZE ? malloc(size) : NULL;
}

static void archive_free(ISzAllocPtr allocator, void *address)
{
    (void)allocator;
    free(address);
}

static const ISzAlloc archive_allocator = { archive_alloc, archive_free };

struct rom_archive {
    enum archive_format format;
    mz_zip_archive zip;
    CSzArEx seven_zip;
    struct archive_stream source;
    UInt32 block;
    Byte *buffer;
    size_t buffer_size;
};

struct archive_member {
    char name[512];
    size_t size;
    uint32_t crc;
    bool has_crc;
};

/* An iQue image can include the 32-byte prefix in addition to the ROM. */
enum { ARCHIVE_MEMBER_MAX_SIZE = CART_ROM_MAX_SIZE + 0x20 };

static uint32_t open_archive(struct rom_archive *archive, const void *data, size_t size)
{
    archive->format = archive_format(data, size);
    if (archive->format == ARCHIVE_ZIP) {
        if (!mz_zip_reader_init_mem(&archive->zip, data, size, 0)) return 0;
        return mz_zip_reader_get_num_files(&archive->zip);
    }
    if (archive->format == ARCHIVE_7Z) {
        archive->source = (struct archive_stream){
            { archive_look, archive_skip, archive_read, archive_seek }, data, size, 0
        };
        archive->block = UINT32_MAX;
        CrcGenerateTable();
        SzArEx_Init(&archive->seven_zip);
        if (SzArEx_Open(&archive->seven_zip, &archive->source.stream,
                        &archive_allocator, &archive_allocator) == SZ_OK)
            return archive->seven_zip.NumFiles;
    }
    return 0;
}

static void close_archive(struct rom_archive *archive)
{
    if (archive->format == ARCHIVE_ZIP && archive->zip.m_pState) mz_zip_reader_end(&archive->zip);
    if (archive->format == ARCHIVE_7Z) {
        free(archive->buffer);
        SzArEx_Free(&archive->seven_zip, &archive_allocator);
    }
}

static bool get_member(struct rom_archive *archive, uint32_t index, struct archive_member *out)
{
    if (archive->format == ARCHIVE_ZIP) {
        mz_zip_archive_file_stat entry;
        if (!mz_zip_reader_file_stat(&archive->zip, index, &entry) ||
            entry.m_is_directory || !entry.m_is_supported || entry.m_uncomp_size > ARCHIVE_MEMBER_MAX_SIZE)
            return false;
        memcpy(out->name, entry.m_filename, sizeof(out->name));
        out->name[sizeof(out->name) - 1] = 0;
        out->size = (size_t)entry.m_uncomp_size;
        out->crc = entry.m_crc32;
        out->has_crc = true;
        return true;
    }

    const CSzArEx *db = &archive->seven_zip;
    const uint64_t size = SzArEx_GetFileSize(db, index);
    if (SzArEx_IsDir(db, index) || size > ARCHIVE_MEMBER_MAX_SIZE) return false;
    out->size = (size_t)size;
    out->has_crc = SzBitWithVals_Check(&db->CRCs, index);
    out->crc = out->has_crc ? db->CRCs.Vals[index] : 0;
    out->name[0] = 0;
    uint16_t utf16[512];
    size_t chars = SzArEx_GetFileNameUtf16(db, index, NULL);
    if (chars && chars <= sizeof(utf16) / sizeof(*utf16)) {
        SzArEx_GetFileNameUtf16(db, index, utf16);
        size_t bytes;
        if (utf16_conv_utf8(NULL, &bytes, utf16, chars - 1) && bytes < sizeof(out->name)) {
            utf16_conv_utf8((uint8_t *)out->name, &bytes, utf16, chars - 1);
            out->name[bytes] = 0;
        }
    }
    return true;
}

static const uint8_t *extract_7z_member(struct rom_archive *archive, uint32_t index, size_t size)
{
    size_t offset, extracted;
    if (SzArEx_Extract(&archive->seven_zip, &archive->source.stream, index, &archive->block,
                     &archive->buffer, &archive->buffer_size, &offset, &extracted,
                     &archive_allocator, &archive_allocator) != SZ_OK || extracted != size)
        return NULL;
    return archive->buffer + offset;
}

static bool extract_member(struct rom_archive *archive, uint32_t index, uint8_t *data, size_t size)
{
    if (archive->format == ARCHIVE_ZIP)
        return mz_zip_reader_extract_to_mem(&archive->zip, index, data, size, 0) != 0;
    const uint8_t *member = extract_7z_member(archive, index, size);
    if (!member) return false;
    memcpy(data, member, size);
    return true;
}

static bool is_cartridge_member(struct rom_archive *archive, uint32_t index, size_t size)
{
    if (size < 0x1000 || (size & 3)) return false;

    /* Read past the optional 32-byte iQue prefix as well as the normal header. */
    uint8_t prefix[0x24];
    const uint8_t *header = prefix;
    if (archive->format == ARCHIVE_ZIP) {
        mz_zip_reader_extract_iter_state *reader = mz_zip_reader_extract_iter_new(&archive->zip, index, 0);
        if (!reader) return false;
        const size_t read = mz_zip_reader_extract_iter_read(reader, prefix, sizeof(prefix));
        mz_zip_reader_extract_iter_free(reader);
        if (read != sizeof(prefix)) return false;
    } else {
        header = extract_7z_member(archive, index, size);
        if (!header) return false;
    }
    if (rom_has_valid_header(header)) return size <= CART_ROM_MAX_SIZE;
    return size > 0x1020 && rom_has_valid_header(header + 0x20);
}

static const char *member_basename(const char *name, const char *end)
{
    const char *base = name;
    for (; name < end; ++name)
        if (*name == '/' || *name == '\\') base = name + 1;
    return base;
}

static bool matches_chip(const struct archive_member *entry, const struct aleck64_rom_set *set, unsigned chip)
{
    const uint32_t crc = chip == 0 ? set->first_crc : set->second_crc;
    if (!crc || entry->size != set->first_size) return false;
    if (entry->has_crc) return entry->crc == crc;
    const char *base = member_basename(entry->name, entry->name + strlen(entry->name));
    return strlen(base) == strlen(set->chips[chip]) && path_equal(base, set->chips[chip], strlen(base));
}

static unsigned ique_app_name_rank(const char *cmd_name, const char *app_name, uint32_t id)
{
    const char *cmd_base = member_basename(cmd_name, cmd_name + strlen(cmd_name));
    const char *app_base = member_basename(app_name, app_name + strlen(app_name));
    const size_t directory = (size_t)(cmd_base - cmd_name);
    if ((size_t)(app_base - app_name) != directory || !path_equal(cmd_name, app_name, directory)) return 0;

    const bool has_extension = rom_has_extension(app_base, ".app");
    const size_t app_stem = strlen(app_base) - (has_extension ? 4 : 0);
    const size_t cmd_stem = strlen(cmd_base) - 4;
    if (app_stem == cmd_stem && path_equal(cmd_base, app_base, app_stem)) return has_extension ? 5 : 3;

    char hex_id[9], decimal_id[11];
    snprintf(hex_id, sizeof(hex_id), "%08" PRIx32, id);
    if (app_stem == 8 && path_equal(app_base, hex_id, 8)) return has_extension ? 4 : 2;
    snprintf(decimal_id, sizeof(decimal_id), "%" PRIu32, id);
    return !has_extension && !strcmp(app_base, decimal_id) ? 1 : 0;
}

enum archived_ique_result { ARCHIVED_IQUE_UNMATCHED, ARCHIVED_IQUE_LOADED, ARCHIVED_IQUE_FAILED };

static enum archived_ique_result load_ique_pair(struct rom_archive *archive, uint32_t count,
    uint32_t cmd_index, uint32_t selected_index, const char *path, uint8_t **rom,
    size_t *rom_size, struct ique_load_context *ique)
{
    struct archive_member cmd_entry;
    struct ique_cmd cmd;
    if (!get_member(archive, cmd_index, &cmd_entry) || cmd_entry.size != sizeof(cmd.bytes) ||
        !extract_member(archive, cmd_index, cmd.bytes, sizeof(cmd.bytes)) || !ique_parse_cmd(&cmd)) {
        if (selected_index != cmd_index) return ARCHIVED_IQUE_UNMATCHED;
        core_log(CORE_LOG_ERROR, "Archive contains an invalid iQue game .cmd.");
        return ARCHIVED_IQUE_FAILED;
    }

    uint32_t app_index = UINT32_MAX;
    size_t app_size = 0;
    unsigned best_rank = 0;
    bool ambiguous = false;
    const bool selected_app = selected_index != UINT32_MAX && selected_index != cmd_index;
    const uint32_t first = selected_app ? selected_index : 0;
    const uint32_t end = selected_app ? selected_index + 1 : count;
    for (uint32_t i = first; i < end; ++i) {
        struct archive_member entry;
        if (i == cmd_index || !get_member(archive, i, &entry)) continue;
        const unsigned rank = ique_app_name_rank(cmd_entry.name, entry.name, cmd.id);
        if (rank > best_rank) {
            best_rank = rank;
            app_index = i;
            app_size = entry.size;
            ambiguous = false;
        } else if (rank && rank == best_rank) {
            ambiguous = true;
        }
    }
    if (app_index == UINT32_MAX) {
        if (selected_index != cmd_index) return ARCHIVED_IQUE_UNMATCHED;
        core_log(CORE_LOG_ERROR, "No matching iQue game payload found in the archive.");
        return ARCHIVED_IQUE_FAILED;
    }
    if (ambiguous || !ique_app_size_matches(&cmd, app_size)) {
        core_log(CORE_LOG_ERROR, "The iQue .cmd needs one matching payload of the specified size.");
        return ARCHIVED_IQUE_FAILED;
    }

    void *owned = malloc(app_size);
    const void *data = owned;
    const char *cmd_base = member_basename(cmd_entry.name, cmd_entry.name + strlen(cmd_entry.name));
    if (!owned || !extract_member(archive, app_index, owned, app_size) ||
        !ique_decode_app(&cmd, path, cmd_base, &data, &app_size, &owned, ique)) {
        free(owned);
        return ARCHIVED_IQUE_FAILED;
    }
    *rom = owned;
    *rom_size = app_size;
    return ARCHIVED_IQUE_LOADED;
}

bool load_rom_archive(const void *data, size_t size, const char *path, uint8_t **rom,
                      size_t *rom_size, enum aleck64_game *game, bool *ique_app,
                      struct ique_load_context *ique)
{
    struct rom_archive archive = {0};
    const uint32_t count = open_archive(&archive, data, size);
    const char *hash = rom_archive_separator(path);
    const char *selected_member = hash ? hash + 1 : NULL;
    const char *archive_end = hash ? hash : path ? path + strlen(path) : NULL;
    const char *archive_name = path ? member_basename(path, archive_end) : "";
    size_t stem_length = archive_end ? (size_t)(archive_end - archive_name) : 0;
    if (stem_length >= 4 && path_equal(archive_end - 4, ".zip", 4)) stem_length -= 4;
    else if (stem_length >= 3 && path_equal(archive_end - 3, ".7z", 3)) stem_length -= 3;

    uint32_t chips[ROM_SET_COUNT][2];
    for (unsigned i = 0; i < ROM_SET_COUNT; ++i)
        chips[i][0] = chips[i][1] = UINT32_MAX;

    uint32_t explicit_member = UINT32_MAX;
    uint32_t cmd_member = UINT32_MAX, same_stem_cmd = UINT32_MAX;
    unsigned cmd_count = 0;
    const bool explicit_cmd = rom_has_extension(selected_member, ".cmd");
    const bool explicit_app = rom_has_extension(selected_member, ".app");
    const size_t selected_stem = explicit_app ? strlen(selected_member) - 4 : 0;
    struct archive_member entry;
    for (uint32_t i = 0; i < count; ++i) {
        if (!get_member(&archive, i, &entry)) continue;
        const bool selected = selected_member && strlen(entry.name) == strlen(selected_member) &&
            path_equal(entry.name, selected_member, strlen(entry.name));
        if (selected && (explicit_cmd || entry.size >= 0x1000)) explicit_member = i;
        if (rom_has_extension(entry.name, ".cmd") && entry.size == IQUE_CMD_SIZE) {
            cmd_member = i;
            ++cmd_count;
            if (explicit_app && strlen(entry.name) == selected_stem + 4 &&
                path_equal(entry.name, selected_member, selected_stem))
                same_stem_cmd = i;
        }
        for (unsigned set = 0; set < ROM_SET_COUNT; ++set) {
            for (unsigned chip = 0; chip < 2; ++chip) {
                if (matches_chip(&entry, &rom_sets[set], chip) &&
                    (chips[set][chip] == UINT32_MAX || selected))
                    chips[set][chip] = i;
            }
        }
    }

    if (explicit_cmd && explicit_member == UINT32_MAX) {
        core_log(CORE_LOG_ERROR, "The selected iQue .cmd was not found in the archive.");
        goto done;
    }

    unsigned matched = ROM_SET_COUNT, named = ROM_SET_COUNT, selected = ROM_SET_COUNT, set_count = 0;
    for (unsigned i = 0; i < ROM_SET_COUNT; ++i) {
        if (chips[i][0] == UINT32_MAX) continue;
        matched = i;
        ++set_count;
        if (strlen(rom_sets[i].name) == stem_length && path_equal(rom_sets[i].name, archive_name, stem_length))
            named = i;
        if (explicit_member != UINT32_MAX &&
            (explicit_member == chips[i][0] || explicit_member == chips[i][1]))
            selected = i;
    }
    if (selected != ROM_SET_COUNT) matched = selected;
    else if (named != ROM_SET_COUNT) matched = named;
    else if (set_count > 1) {
        core_log(CORE_LOG_ERROR, "Archive contains several Aleck64 sets. Select a program chip or use a split set.");
        goto done;
    }

    const struct aleck64_rom_set *set = matched == ROM_SET_COUNT ? NULL : &rom_sets[matched];
    const uint32_t cmd_index = explicit_cmd ? explicit_member :
        same_stem_cmd != UINT32_MAX ? same_stem_cmd : cmd_count == 1 ? cmd_member : UINT32_MAX;
    if (ique && cmd_index != UINT32_MAX && (!set || explicit_cmd || explicit_app)) {
        const enum archived_ique_result result = load_ique_pair(&archive, count, cmd_index, explicit_member,
                                                               path, rom, rom_size, ique);
        if (result != ARCHIVED_IQUE_UNMATCHED) {
            *game = ALECK64_NONE;
            *ique_app = true;
            goto done;
        }
    }
    if (set && set->second_crc && chips[matched][1] == UINT32_MAX) {
        core_log(CORE_LOG_ERROR, "Aleck64 set %s is missing its second program ROM chip.", set->name);
        goto done;
    }
    uint32_t cartridge = explicit_member;
    if (!set) {
        if (cartridge == UINT32_MAX) {
            for (uint32_t i = 0; i < count; ++i) {
                if (!get_member(&archive, i, &entry) || !is_cartridge_member(&archive, i, entry.size))
                    continue;
                if (cartridge != UINT32_MAX) {
                    core_log(CORE_LOG_ERROR, "Archive contains multiple cartridge ROMs.");
                    goto done;
                }
                cartridge = i;
            }
        }
        if (cartridge == UINT32_MAX || !get_member(&archive, cartridge, &entry)) goto done;
    }

    const size_t first_size = set ? set->first_size : entry.size;
    const size_t second_size = set && set->second_crc ? first_size : 0;
    uint8_t *result = malloc(first_size + second_size);
    if (!result) goto done;
    if (!extract_member(&archive, set ? chips[matched][0] : cartridge, result, first_size) ||
        (second_size && !extract_member(&archive, chips[matched][1], result + first_size, second_size)) ||
        (set && encoding_crc32(0, result, first_size) != set->first_crc) ||
        (second_size && encoding_crc32(0, result + first_size, second_size) != set->second_crc)) {
        free(result);
        goto done;
    }
    *rom = result;
    *rom_size = first_size + second_size;
    *game = set ? set->game : ALECK64_NONE;
    *ique_app = !set && rom_has_extension(entry.name, ".app");

done:
    close_archive(&archive);
    return *rom != NULL;
}

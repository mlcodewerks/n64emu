/* Headless native host for the IS-Viewer ROM checks in run_roms.py. */
#include "core/api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned frame;
static bool accu, done;

static n64emu_input input(void *opaque, unsigned port)
{
    (void)opaque;
    bool start = accu && !port && frame >= 85 && frame <= 92;
    return (n64emu_input){start ? 1u << N64EMU_START : 0, 0, 0};
}

static void log_line(void *opaque, unsigned level, const char *message)
{
    (void)opaque;
    printf("%6u [%u] %s", frame, level, message);
    if (!*message || message[strlen(message) - 1] != '\n') putchar('\n');
    if (accu && strstr(message, "IS64: ACCU64/1 END ")) done = true;
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    accu = strcmp(argv[1], "accu") == 0;
    unsigned limit = accu ? 14000 : !strcmp(argv[1], "bench") ? 240 :
        !strcmp(argv[1], "base") ? 550 : !strcmp(argv[1], "full") ? 1600 : 0;
    if (!limit) return 2;
    FILE *f = fopen(argv[2], "rb");
    if (!f) {
        perror(argv[2]);
        return 2;
    }
    long size = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
    rewind(f);
    void *rom = size > 0 ? malloc((size_t)size) : NULL;
    bool loaded = rom && fread(rom, 1, (size_t)size, f) == (size_t)size;
    fclose(f);
    if (!loaded) {
        fprintf(stderr, "Could not read %s\n", argv[2]);
        free(rom);
        return 2;
    }
    n64emu_host host = {.input = input, .log = log_line, .system_directory = "."};
    int status = 2;
    if (n64emu_init(&host)) {
        for (unsigned i = 1; i < 4; ++i) n64emu_set_controller(i, false);
        if (n64emu_set_option("n64emu_cycle_timing", "on") &&
            n64emu_load(argv[2], rom, (size_t)size)) {
            for (frame = 1; frame <= limit && !done; ++frame) {
                n64emu_run();
                if (frame % 300 == 0) fflush(stdout);
            }
            n64emu_unload();
            status = 0;
        }
        n64emu_deinit();
    }
    free(rom);
    return fflush(stdout) || ferror(stdout) ? 2 : status;
}

/* Run the real libretro audio queue and sinc resampler without a ROM. */
#include <assert.h>
#include <string.h>
#include <libretro.h>
#include <audio/audio_resampler.h>
#include "core/audio.h"
#include "libretro_audio.inc"
#include "device/rcp/rcp.h"

extern size_t audio_sync_queued, audio_sync_due;
static uint64_t delivered;
static resampler_simd_mask_t simd;

static size_t RETRO_CALLCONV receive(const int16_t *data, size_t frames)
{
    (void)data;
    delivered += frames;
    return frames;
}

retro_audio_sample_batch_t audio_batch_cb = receive;

static int16_t captured[4096];
static size_t captured_frames, write_limit;
static size_t RETRO_CALLCONV capture(const int16_t *data, size_t frames)
{
    if (frames > write_limit) frames = write_limit;
    assert(captured_frames + frames <= 2048);
    memcpy(captured + 2 * captured_frames, data, frames * 2 * sizeof(*data));
    captured_frames += frames;
    return frames;
}

static void check_frontend_audio(void)
{
    int16_t input[2 * 736];
    for (int i = 0; i < 736; ++i) {
        input[2*i] = (int16_t)((i % 100) * 200 - 10000);
        input[2*i+1] = -input[2*i];
    }
    frontend_audio = capture;
    write_limit = 2048;
    reset_recovery();
    for (unsigned field = 0; field < 10; ++field) {
        buffer_status(true, 0, true);
        prepare_audio(false);
        captured_frames = 0;
        assert(submit_audio(input, 736) == 736 && captured_frames == 736);
    }
    buffer_status(true, 50, false);
    captured_frames = 0;
    assert(submit_audio(input, 736) == 736 && captured_frames == 736);
    assert(!memcmp(input, captured, sizeof(input)));

    buffer_status(true, 20, true);
    captured_frames = 0;
    write_limit = 0;
    assert(submit_audio(input, 736) == 0);
    write_limit = 71;
    assert(submit_audio(input, 736) == 736);
    /* The next source batch must wait for every pending output sample. */
    buffer_status(true, 60, false);
    prepare_audio(false);
    for (unsigned i = 0; i < 18 && !submit_audio(input, 1); ++i) {}
    assert(captured_frames == 1237);
    for (size_t i = 0; i < 1236 * 2; ++i) assert(captured[i] == input[i % 200]);
    assert(captured[2472] == input[0] && captured[2473] == input[1]);

    write_limit = 2048;
    captured_frames = 0;
    buffer_status(true, 1, true);
    assert(submit_audio(input, 736) == 736 && captured_frames == 1736);
    for (size_t i = 0; i < captured_frames * 2; ++i) assert(captured[i] == input[i % 200]);
    captured_frames = 0;
    prepare_audio(true);
    assert(submit_audio(input, 736) == 736 && captured_frames == 736);
    buffer_status(false, 0, true);
    assert(submit_audio(input, 736) == 736 && captured_frames == 1472);
    reset_recovery();
}

/* Select the production driver directly, without frontend feature detection. */
bool retro_resampler_realloc(void **data, const retro_resampler_t **driver,
        const char *name, enum resampler_quality quality, double bandwidth)
{
    assert(!strcmp(name, "sinc"));
    *driver = &sinc_resampler;
    *data = sinc_resampler.init(NULL, bandwidth, quality, simd);
    assert(*data);
    return true;
}

static void check_clock(void)
{
    /* An exact sample boundary after 125 fractional fields. */
    for (int i = 1; i <= 125; ++i) {
        audio_end_frame_libretro(780000);
        assert(delivered == UINT64_C(780000) * i * 44100 / 46875000);
    }
    audio_end_frame_libretro(1062);
    reset_audio_timeline_libretro(NULL);
    delivered = 0;
    audio_end_frame_libretro(1);
    assert(delivered == 0);
}

static void check_hour(resampler_simd_mask_t mask)
{
    struct vi_controller vi = {0};
    struct ai_controller ai = {0};
    const uint64_t count_hz = 46875000, divider = 2214;
    const uint64_t end = 3600 * count_hz;
    uint64_t ticks = 0, consumed = 0;
    static const int16_t silence[512 * 2] = {0};
    vi.clock = 48681812;
    ai.vi = &vi;
    ai.regs[AI_DACRATE_REG] = 2212; /* even setting shares the next odd period */
    assert(ai_dac_period(ai.regs[AI_DACRATE_REG]) == divider);
    simd = mask;
    reset_audio_timeline_libretro(&ai);
    delivered = 0;
    audio_end_frame_libretro(0);
    size_t preroll = audio_sync_queued;

    while (ticks < end) {
        uint64_t delta = 782031 + (ticks & 3);
        if (delta > end - ticks) delta = end - ticks;
        ticks += delta;
        uint64_t input = ticks * vi.clock / count_hz / divider;
        assert(input - consumed <= 512);
        g_libretro_audio_backend.push_samples(&ai, silence, (input - consumed) * 4);
        consumed = input;
        audio_end_frame_libretro(delta);
        assert(delivered == ticks * 44100 / count_hz);
        assert(audio_sync_due == 0);
    }
    /* The sinc driver emits position zero before consuming the first input. */
    uint64_t produced = ((consumed + 1) * divider * 44100 + vi.clock - 1) / vi.clock;
    assert(delivered + audio_sync_queued == preroll + produced);
}

int main(void)
{
    check_frontend_audio();
    init_audio_libretro(2048);
    check_clock();
    check_hour(0);
#ifdef __SSE__
    check_hour(RESAMPLER_SIMD_SSE);
#endif
    deinit_audio_libretro();
    return 0;
}

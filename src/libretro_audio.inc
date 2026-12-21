#include "core/audio_recovery.h"

static retro_audio_sample_batch_t frontend_audio;

/* Only the frontend knows how much playback time remains. The AI and
 * core audio queue must always advance at the guest clock rate. */
enum { output_rate = 44100, max_field_frames = 1024, max_lag = output_rate * 12 / 1000 };
static struct {
    double demand, credit;
    bool critical;
    unsigned warmup;
    size_t first, end;
    int16_t pcm[2 * (max_field_frames + 2 * max_lag)];
} recovery;

static void reset_recovery(void)
{
    recovery.demand = recovery.credit = 0;
    recovery.critical = false;
    recovery.warmup = 0;
    recovery.first = recovery.end = 0;
}

static void RETRO_CALLCONV buffer_status(bool active, unsigned occupancy, bool underrun)
{
    recovery.demand = 0;
    if (!active) {
        reset_recovery();
        return;
    }
    /* Empty buffers during startup are normal. Allow the frontend to
     * prime before reacting to its first low-water notification. */
    if (recovery.warmup < 10) {
        ++recovery.warmup;
        return;
    }
    /* Status is sampled before emulation. Start below the midpoint to
     * leave room for one field of playback before the next submission. */
    recovery.critical = occupancy < 15;
    if (occupancy < 40)
        recovery.demand = underrun ? 0.75 : (40 - occupancy) / 12.0;
}

static size_t RETRO_CALLCONV submit_audio(const int16_t *data, size_t frames)
{
    /* Finish a short frontend write before accepting more guest samples.
     * The extra output frames never count against the core's input budget. */
    if (recovery.first < recovery.end) {
        size_t left = recovery.end - recovery.first;
        size_t written = frontend_audio(recovery.pcm + 2 * recovery.first, left);
        if (written > left) return 0;
        recovery.first += written;
        if (written < left) return 0;
    }
    if (!recovery.demand || frames > max_field_frames)
        return frontend_audio(data, frames);
    double credit = recovery.credit;
    size_t lag = audio_recovery_lag(data, frames, output_rate, recovery.demand, &credit);
    if (!lag) {
        size_t accepted = frontend_audio(data, frames);
        if (accepted == frames) recovery.credit = credit;
        return accepted;
    }
    audio_recovery_render(recovery.pcm, data, frames, output_rate, lag);
    /* A single splice cannot keep up with consecutive 30+ ms fields.
     * Reuse the matched period only while the FIFO is close to empty.
     * The crossfade fits inside the period, so both joins are smooth. */
    size_t output = frames + lag;
    if (recovery.critical) {
        memmove(recovery.pcm + 4 * lag, recovery.pcm + 2 * lag, frames * 2 * sizeof(int16_t));
        output += lag;
    }
    size_t written = frontend_audio(recovery.pcm, output);
    if (!written || written > output) return 0;
    recovery.credit = credit;
    recovery.first = written;
    recovery.end = output;
    return frames;
}

static void prepare_audio(bool fast)
{
    if (fast) reset_recovery();
    if (!recovery.demand) recovery.credit = 0;
}

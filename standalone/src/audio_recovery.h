#pragma once
#include "../../src/core/audio_recovery.h"
#include <cstddef>
#include <cstdint>
#include <vector>

// Producer-side overlap-add for sustained slow frames. Keep the DAC clock
// and the normal resampler ratio independent of emulation speed.
class AudioRecovery {
  public:
    void reset() { credit = 0; }

    size_t extend(const int16_t *pcm, size_t frames, unsigned rate, size_t queued, bool playing) {
        // Leave one video field of headroom below the queue midpoint.
        const size_t threshold = rate * 112 / 1000;
        const double demand = playing && queued < threshold ? double(threshold - queued) / (rate * 0.040) : 0;
        const auto lag = audio_recovery_lag(pcm, frames, rate, demand, &credit);
        if (!lag) return 0;
        buffer.resize(2 * (frames + lag));
        audio_recovery_render(buffer.data(), pcm, frames, rate, lag);
        return lag;
    }

    const int16_t *data() const { return buffer.data(); }

  private:
    double credit = 0;
    std::vector<int16_t> buffer;
};

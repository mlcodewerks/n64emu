#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <numeric>

class FrameTimes {
  public:
    static constexpr std::array<int, 3> window_sizes{200, 600, 1200};

    struct Summary {
        float latest, minimum, maximum, mean, p1, p99;
    };

    int window() const { return selected_window; }
    int capacity() const { return window_sizes[selected_window]; }
    int size() const { return count; }
    const float *data() const { return samples.data(); }
    int plot_offset() const { return count == capacity() ? next : 0; }

    void set_window(int selection) {
        if (selection == selected_window || selection < 0 || selection >= int(window_sizes.size()))
            return;
        selected_window = selection;
        count = next = 0;
    }

    void clear() {
        count = next = 0;
        minimum = std::numeric_limits<float>::infinity();
        maximum = 0;
    }

    void record(uint64_t nanoseconds) {
        const float milliseconds = static_cast<float>(nanoseconds / 1e6);
        samples[next] = milliseconds;
        const int limit = capacity();
        next = (next + 1) % limit;
        count = std::min(count + 1, limit);
        minimum = std::min(minimum, milliseconds);
        maximum = std::max(maximum, milliseconds);
    }

    Summary summarize() const {
        if (!count)
            return {};
        // Calculate the rolling percentiles only when the tracker is displayed.
        auto sorted = samples;
        const auto end = sorted.begin() + count;
        std::sort(sorted.begin(), end);
        const auto percentile = [&](float fraction) {
            const float position = fraction * (count - 1);
            const int lower = static_cast<int>(position);
            const int upper = std::min(lower + 1, count - 1);
            return sorted[lower] + (sorted[upper] - sorted[lower]) * (position - lower);
        };
        const int latest = (next + capacity() - 1) % capacity();
        return {samples[latest], minimum, maximum,
                static_cast<float>(std::accumulate(sorted.begin(), end, 0.0) / count),
                percentile(0.01f), percentile(0.99f)};
    }

  private:
    std::array<float, window_sizes.back()> samples{};
    int selected_window = 0;
    int count = 0, next = 0;
    float minimum = std::numeric_limits<float>::infinity(), maximum = 0;
};

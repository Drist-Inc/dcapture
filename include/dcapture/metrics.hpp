#pragma once

#include "dcapture/types.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace dcapture {

    struct DurationStats {
        uint64_t count = 0;
        int64_t sum_us = 0;
        int64_t max_us = 0;

        void record(Duration sample) noexcept {
            if (sample < Duration::zero())
                return;
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(sample).count();
            if (us < 0)
                return;
            ++count;
            if (sum_us > std::numeric_limits<int64_t>::max() - us)
                sum_us = std::numeric_limits<int64_t>::max();
            else
                sum_us += us;
            if (us > max_us)
                max_us = us;
        }

        [[nodiscard]] double average_ms() const noexcept {
            return count > 0 ? (static_cast<double>(sum_us) / static_cast<double>(count)) / 1000.0 : 0.0;
        }

        [[nodiscard]] double max_ms() const noexcept { return static_cast<double>(max_us) / 1000.0; }
    };

    struct CaptureMetrics {
        uint64_t frames_fresh = 0;
        uint64_t frames_repeated = 0;
        uint64_t frames_rate_limited = 0;
        uint64_t frames_gated_idle = 0;
        uint64_t frames_dropped_no_slot = 0;
        uint64_t upstream_skipped = 0;
        uint64_t fallbacks_to_cpu = 0;
        uint64_t pause_transitions = 0;
        uint64_t backend_restarts = 0;
        int source_width = 0;
        int source_height = 0;
        bool gpu_active = false;
        DurationStats poll_latency;
        DurationStats frame_interval;
        DurationStats frame_age;
    };

} // namespace dcapture

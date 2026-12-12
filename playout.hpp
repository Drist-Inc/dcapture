#pragma once

#include "utils/metrics.hpp"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

namespace driscord::media {
    struct InboundRtpStream;

    namespace detail {
        // The native sink records timestamps only. The LiveKit worker samples them
        // alongside the subscriber's RTP counters and controls WebRTC's playout.
        class ScreenPlayout final {
        public:
            using Clock = utils::MetricsClock;
            void observe(uint32_t rtp_timestamp, Clock::time_point now);
            [[nodiscard]] std::chrono::milliseconds
            update(const InboundRtpStream* stream, std::optional<double> rtt_seconds, Clock::time_point now);
            [[nodiscard]] std::chrono::milliseconds delay() const;

        private:
            struct Cadence {
                uint64_t ticks = 0;
                unsigned intervals = 0;
                unsigned late = 0;
            };
            struct Baseline {
                Clock::time_point at;
                std::string id;
                uint64_t received;
                std::optional<int64_t> lost;
                std::optional<uint32_t> nacks;
            };
            std::mutex mutex_;
            std::optional<Clock::time_point> last_frame_;
            uint32_t last_timestamp_ = 0;
            Cadence cadence_;

            std::optional<Baseline> previous_;
            Clock::time_point hold_until_{};
            std::chrono::milliseconds delay_{};
        };
    } // namespace detail
} // namespace driscord::media

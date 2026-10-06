#pragma once

#include <chrono>

namespace driscord::media {

    class CaptureHold {
    public:
        using Clock = std::chrono::steady_clock;

        static constexpr std::chrono::milliseconds kStallAfter{1000};
        static constexpr std::chrono::milliseconds kRetryEvery{500};

        explicit CaptureHold(Clock::time_point start);

        void on_live(Clock::time_point now);

        void on_hidden();

        void on_unavailable(Clock::time_point now);

        [[nodiscard]] bool paused() const;

        [[nodiscard]] bool should_probe(Clock::time_point now);

        [[nodiscard]] bool should_repeat(Clock::time_point now);

    private:
        static bool take_turn(Clock::time_point& last, Clock::time_point now);

        Clock::time_point last_live_;
        Clock::time_point last_probe_{};
        Clock::time_point last_repeat_{};
        bool paused_ = false;
    };

} // namespace driscord::media

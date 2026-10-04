#pragma once

#include <chrono>

namespace driscord::media {

class CaptureHold {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr std::chrono::milliseconds kStallAfter { 1000 };
    static constexpr std::chrono::milliseconds kRetryEvery { 500 };

    explicit CaptureHold(Clock::time_point start)
        : last_live_(start)
    {
    }

    void on_live(Clock::time_point now)
    {
        last_live_ = now;
        paused_ = false;
    }

    void on_hidden() { paused_ = true; }

    void on_unavailable(Clock::time_point now)
    {
        if (now - last_live_ >= kStallAfter) {
            paused_ = true;
        }
    }

    [[nodiscard]] bool paused() const { return paused_; }

    [[nodiscard]] bool should_probe(Clock::time_point now)
    {
        return !paused_ || take_turn(last_probe_, now);
    }

    [[nodiscard]] bool should_repeat(Clock::time_point now)
    {
        return paused_ && take_turn(last_repeat_, now);
    }

private:
    static bool take_turn(Clock::time_point& last, Clock::time_point now)
    {
        if (last != Clock::time_point { } && now - last < kRetryEvery) {
            return false;
        }
        last = now;
        return true;
    }

    Clock::time_point last_live_;
    Clock::time_point last_probe_ { };
    Clock::time_point last_repeat_ { };
    bool paused_ = false;
};

}

#include "media/video/screen/capture_hold.hpp"

namespace driscord::media {

    CaptureHold::CaptureHold(Clock::time_point start)
        : last_live_(start) {}

    void CaptureHold::on_live(Clock::time_point now) {
        last_live_ = now;
        paused_ = false;
    }

    void CaptureHold::on_hidden() { paused_ = true; }

    void CaptureHold::on_unavailable(Clock::time_point now) {
        if (now - last_live_ >= kStallAfter) {
            paused_ = true;
        }
    }

    bool CaptureHold::paused() const { return paused_; }

    bool CaptureHold::should_probe(Clock::time_point now) { return !paused_ || take_turn(last_probe_, now); }

    bool CaptureHold::should_repeat(Clock::time_point now) { return paused_ && take_turn(last_repeat_, now); }

    bool CaptureHold::take_turn(Clock::time_point& last, Clock::time_point now) {
        if (last != Clock::time_point{} && now - last < kRetryEvery) {
            return false;
        }
        last = now;
        return true;
    }

} // namespace driscord::media

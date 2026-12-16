#include "media/video/screen/capture_hold.hpp"

#include <algorithm>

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

    std::optional<CaptureHold::Clock::time_point> CaptureHold::next_deadline(Clock::time_point now,
                                                                             bool include_probe) const {
        if (!paused_) {
            return std::nullopt;
        }
        const auto repeat_at = last_repeat_ == Clock::time_point{} ? now : last_repeat_ + kRetryEvery;
        auto next = repeat_at;
        if (include_probe) {
            const auto probe_at = last_probe_ == Clock::time_point{} ? now : last_probe_ + kRetryEvery;
            next = std::min(next, probe_at);
        }
        return std::max(now, next);
    }

    bool CaptureHold::take_turn(Clock::time_point& last, Clock::time_point now) {
        if (last != Clock::time_point{} && now - last < kRetryEvery) {
            return false;
        }
        last = now;
        return true;
    }

    void CaptureHeartbeat::on_frame(Clock::time_point now) { last_frame_ = now; }

    bool
    CaptureHeartbeat::should_repeat(Clock::time_point now, Clock::duration next_capture, bool refresh_requested) const {
        if (refresh_requested || !last_frame_)
            return true;
        // Send on the last capture tick before the heartbeat deadline.
        const auto lookahead =
            std::clamp(next_capture, Clock::duration::zero(), Clock::duration(kCaptureIdleRepeatEvery));
        return now + lookahead >= *last_frame_ + kCaptureIdleRepeatEvery;
    }

} // namespace driscord::media

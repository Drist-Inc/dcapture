#include "dcapture/pacing.hpp"

#include "core/time_math.hpp"

#include <algorithm>
#include <cstdint>

namespace dcapture {
    namespace {

        constexpr int64_t kMaxCatchupIntervals = 4;

        [[nodiscard]] Duration interval_for_fps(int fps) noexcept {
            const int clamped = clamp_fps(fps);
            const auto one_sec = std::chrono::duration_cast<Duration>(std::chrono::seconds{1});
            const auto ticks = std::max<Duration::rep>(1, one_sec.count() / clamped);
            return Duration{ticks};
        }

        [[nodiscard]] Duration sanitize_stall_after(Duration stall_after) noexcept {
            return stall_after < Duration::zero() ? Duration::zero() : stall_after;
        }

        [[nodiscard]] Duration sanitize_positive_duration(Duration value, Duration fallback) noexcept {
            return value <= Duration::zero() ? fallback : value;
        }

        // CaptureHold reserves TimePoint::min() as the uninitialized timer sentinel;
        // normalize incoming TimePoint::min() by +1 tick so it never collides.
        [[nodiscard]] constexpr TimePoint normalize_hold_time(TimePoint tp) noexcept {
            if (tp == TimePoint::min())
                return detail::saturating_add(tp, Duration{1});
            return tp;
        }

    } // namespace

    // -------------------------------------------------------------------------
    // CapturePacer
    // -------------------------------------------------------------------------

    CapturePacer::CapturePacer(int max_fps) noexcept
        : max_fps_(clamp_fps(max_fps))
        , interval_(interval_for_fps(max_fps_)) {}

    void CapturePacer::set_max_fps(int max_fps) noexcept {
        const int clamped = clamp_fps(max_fps);
        if (clamped == max_fps_)
            return;
        const Duration old_interval = interval_;
        max_fps_ = clamped;
        interval_ = interval_for_fps(max_fps_);
        if (last_accepted_.has_value()) {
            next_deadline_ = detail::saturating_add(*last_accepted_, interval_);
        } else if (interval_ < old_interval) {
            // Pull-only pacer (on_tick): shift existing deadline earlier immediately when FPS rises.
            const Duration shrink = old_interval - interval_;
            next_deadline_ = detail::saturating_add(next_deadline_, Duration{-shrink.count()});
        }
    }

    void CapturePacer::reset(TimePoint now) noexcept {
        next_deadline_ = now;
        last_accepted_.reset();
    }

    void CapturePacer::on_tick(TimePoint now) noexcept {
        if (last_accepted_.has_value() && now < *last_accepted_)
            last_accepted_.reset();

        if (now < next_deadline_) {
            if (detail::saturating_elapsed(next_deadline_, now) > interval_)
                next_deadline_ = detail::saturating_add(now, interval_);
            return;
        }

        const Duration elapsed = detail::saturating_elapsed(now, next_deadline_);
        if (elapsed >= interval_ * kMaxCatchupIntervals) {
            next_deadline_ = detail::saturating_add(now, interval_);
            return;
        }

        const auto steps = (elapsed / interval_) + 1;
        next_deadline_ = detail::saturating_add(next_deadline_, interval_ * steps);
    }

    bool CapturePacer::allow_push_frame(TimePoint now) noexcept {
        if (!last_accepted_.has_value()) {
            last_accepted_ = now;
            next_deadline_ = detail::saturating_add(now, interval_);
            return true;
        }

        // Re-anchor cleanly on backward clock discontinuity so capture is never suppressed indefinitely.
        if (now < *last_accepted_) {
            last_accepted_ = now;
            next_deadline_ = detail::saturating_add(now, interval_);
            return true;
        }

        // At the saturated TimePoint::max() boundary, reject duplicate publications
        // after one frame has already been accepted at TimePoint::max().
        if (now == TimePoint::max() && *last_accepted_ == TimePoint::max())
            return false;

        if (now < next_deadline_)
            return false;

        last_accepted_ = now;
        on_tick(now);
        return true;
    }

    // -------------------------------------------------------------------------
    // DemandGate
    // -------------------------------------------------------------------------

    DemandGate::DemandGate(DemandState initial) noexcept
        : demand_(initial) {}

    void DemandGate::set_demand(DemandState demand) noexcept { demand_ = demand; }

    void DemandGate::request_refresh() noexcept { refresh_pending_ = true; }

    bool DemandGate::consume_refresh() noexcept {
        const bool was_pending = refresh_pending_;
        refresh_pending_ = false;
        return was_pending;
    }

    // -------------------------------------------------------------------------
    // CaptureHold
    // -------------------------------------------------------------------------

    CaptureHold::CaptureHold(TimePoint start, Duration stall_after, Duration retry_every) noexcept
        : stall_after_(sanitize_stall_after(stall_after))
        , retry_every_(sanitize_positive_duration(retry_every, kDefaultRetryEvery))
        , last_live_(normalize_hold_time(start))
        , last_probe_(TimePoint::min())
        , last_repeat_(TimePoint::min()) {}

    void CaptureHold::on_live(TimePoint now) noexcept {
        last_live_ = normalize_hold_time(now);
        paused_ = false;
        last_probe_ = TimePoint::min();
        last_repeat_ = TimePoint::min();
    }

    void CaptureHold::on_hidden() noexcept { paused_ = true; }

    void CaptureHold::on_secure_desktop() noexcept { paused_ = true; }

    void CaptureHold::on_unavailable(TimePoint now) noexcept {
        const TimePoint t = normalize_hold_time(now);
        if (t < last_live_) {
            // Re-anchor on backward clock discontinuity.
            last_live_ = t;
            return;
        }
        if (detail::saturating_elapsed(t, last_live_) >= stall_after_)
            paused_ = true;
    }

    bool CaptureHold::should_probe(TimePoint now) noexcept {
        return !paused_ || take_turn(last_probe_, normalize_hold_time(now));
    }

    bool CaptureHold::should_repeat(TimePoint now) noexcept {
        return paused_ && take_turn(last_repeat_, normalize_hold_time(now));
    }

    std::optional<TimePoint> CaptureHold::next_deadline(TimePoint now, bool include_probe) const noexcept {
        if (!paused_)
            return std::nullopt;

        const TimePoint t = normalize_hold_time(now);
        const TimePoint max_dl = detail::saturating_add(t, retry_every_);

        const auto turn_deadline = [&](TimePoint last) noexcept -> TimePoint {
            if (last == TimePoint::min())
                return t;
            if (last > t)
                return max_dl;
            return std::min(detail::saturating_add(last, retry_every_), max_dl);
        };

        TimePoint next = turn_deadline(last_repeat_);
        if (include_probe)
            next = std::min(next, turn_deadline(last_probe_));
        return std::max(t, next);
    }

    bool CaptureHold::take_turn(TimePoint& last, TimePoint now) noexcept {
        if (last != TimePoint::min()) {
            // Re-anchor and allow on backward clock jump; otherwise enforce retry_every_.
            if (now >= last && detail::saturating_elapsed(now, last) < retry_every_)
                return false;
        }
        last = now;
        return true;
    }

    // -------------------------------------------------------------------------
    // CaptureHeartbeat
    // -------------------------------------------------------------------------

    CaptureHeartbeat::CaptureHeartbeat(Duration repeat_every) noexcept
        : repeat_every_(sanitize_positive_duration(repeat_every, kDefaultIdleRepeatEvery)) {}

    void CaptureHeartbeat::reset() noexcept { last_frame_.reset(); }

    void CaptureHeartbeat::on_frame(TimePoint now) noexcept { last_frame_ = now; }

    bool CaptureHeartbeat::should_repeat(TimePoint now, Duration next_capture, bool refresh_requested) const noexcept {
        if (refresh_requested || !last_frame_.has_value())
            return true;

        if (now < *last_frame_)
            return false;

        // Repeat on the last capture tick before the heartbeat deadline.
        const Duration lookahead = std::clamp(next_capture, Duration::zero(), repeat_every_);
        const Duration threshold = repeat_every_ - lookahead;
        return detail::saturating_elapsed(now, *last_frame_) >= threshold;
    }

    std::optional<TimePoint> CaptureHeartbeat::next_deadline() const noexcept {
        if (!last_frame_.has_value())
            return std::nullopt;
        return detail::saturating_add(*last_frame_, repeat_every_);
    }

    // -------------------------------------------------------------------------
    // SlotPoolState
    // -------------------------------------------------------------------------

    SlotPoolState::SlotPoolState(size_t capacity) noexcept
        : capacity_(std::min(capacity, kMaxSurfaceSlots)) {}

    std::optional<size_t> SlotPoolState::acquire() noexcept {
        if (capacity_ == 0 || occupied_ >= capacity_)
            return std::nullopt;

        for (size_t offset = 0; offset < capacity_; ++offset) {
            const size_t idx = (cursor_ + offset) % capacity_;
            const uint64_t bit = uint64_t{1} << idx;
            if ((busy_mask_ & bit) == 0) {
                busy_mask_ |= bit;
                ++occupied_;
                cursor_ = (idx + 1) % capacity_;
                return idx;
            }
        }
        return std::nullopt;
    }

    bool SlotPoolState::release(size_t index) noexcept {
        if (index >= capacity_)
            return false;

        const uint64_t bit = uint64_t{1} << index;
        if ((busy_mask_ & bit) == 0)
            return false;

        busy_mask_ &= ~bit;
        --occupied_;
        return true;
    }

    void SlotPoolState::reset() noexcept {
        occupied_ = 0;
        cursor_ = 0;
        busy_mask_ = 0;
    }

} // namespace dcapture

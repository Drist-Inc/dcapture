#pragma once

#include "dcapture/types.hpp"

#include <optional>

namespace dcapture {

    enum class CaptureState : uint8_t
    {
        Stopped,
        Running,
        Paused,
        Failed,
    };

    // High-precision frame pacer without cumulative drift.
    class CapturePacer final {
    public:
        explicit CapturePacer(int max_fps = kDefaultCaptureFps) noexcept;

        void set_max_fps(int max_fps) noexcept;
        [[nodiscard]] int max_fps() const noexcept { return max_fps_; }
        [[nodiscard]] Duration interval() const noexcept { return interval_; }

        void reset(TimePoint now) noexcept;
        [[nodiscard]] TimePoint next_deadline() const noexcept { return next_deadline_; }
        // Advance deadline cleanly after a tick at `now`, avoiding burst catch-up after long pauses.
        void on_tick(TimePoint now) noexcept;
        // Returns true if a frame arriving at `now` should be accepted under the configured max_fps.
        [[nodiscard]] bool allow_push_frame(TimePoint now) noexcept;

    private:
        int max_fps_ = kDefaultCaptureFps;
        Duration interval_{};
        TimePoint next_deadline_{};
        std::optional<TimePoint> last_accepted_{};
    };

    // Backpressure gate: suppresses unnecessary GPU conversion/publishing when nobody consumes frames.
    class DemandGate final {
    public:
        explicit DemandGate(DemandState initial = {}) noexcept;

        void set_demand(DemandState demand) noexcept;
        [[nodiscard]] DemandState demand() const noexcept { return demand_; }
        [[nodiscard]] bool active() const noexcept { return demand_.any_active(); }
        // Request a one-shot frame even if steady-state demand changed recently (e.g., keyframe refresh).
        void request_refresh() noexcept;
        [[nodiscard]] bool consume_refresh() noexcept;
        [[nodiscard]] bool should_process_frame() const noexcept { return demand_.any_active() || refresh_pending_; }

    private:
        DemandState demand_{};
        bool refresh_pending_ = false;
    };

    // Tracks pause/unavailable/secure-desktop state and bounded retry cadence.
    class CaptureHold final {
    public:
        CaptureHold(TimePoint start,
                    Duration stall_after = kDefaultStallAfter,
                    Duration retry_every = kDefaultRetryEvery) noexcept;

        void on_live(TimePoint now) noexcept;
        void on_hidden() noexcept;
        void on_secure_desktop() noexcept;
        void on_unavailable(TimePoint now) noexcept;

        [[nodiscard]] bool paused() const noexcept { return paused_; }
        [[nodiscard]] bool should_probe(TimePoint now) noexcept;
        [[nodiscard]] bool should_repeat(TimePoint now) noexcept;
        [[nodiscard]] std::optional<TimePoint> next_deadline(TimePoint now, bool include_probe = true) const noexcept;

    private:
        bool take_turn(TimePoint& last, TimePoint now) noexcept;

        Duration stall_after_;
        Duration retry_every_;
        TimePoint last_live_{};
        TimePoint last_probe_{};
        TimePoint last_repeat_{};
        bool paused_ = false;
    };

    // Controls idle-frame repetition when the compositor sends no new frame (static screen).
    class CaptureHeartbeat final {
    public:
        explicit CaptureHeartbeat(Duration repeat_every = kDefaultIdleRepeatEvery) noexcept;

        void reset() noexcept;
        void on_frame(TimePoint now) noexcept;
        [[nodiscard]] bool should_repeat(TimePoint now,
                                         Duration next_capture = Duration::zero(),
                                         bool refresh_requested = false) const noexcept;
        [[nodiscard]] std::optional<TimePoint> next_deadline() const noexcept;

    private:
        Duration repeat_every_;
        std::optional<TimePoint> last_frame_{};
    };

    // Bounded fixed-slot ring tracker used by GPU/CPU preview pools.
    class SlotPoolState final {
    public:
        explicit SlotPoolState(size_t capacity) noexcept;

        [[nodiscard]] size_t capacity() const noexcept { return capacity_; }
        [[nodiscard]] size_t occupied() const noexcept { return occupied_; }
        [[nodiscard]] std::optional<size_t> acquire() noexcept;
        bool release(size_t index) noexcept;
        void reset() noexcept;

    private:
        size_t capacity_ = 0;
        size_t occupied_ = 0;
        size_t cursor_ = 0;
        uint64_t busy_mask_ = 0;
    };

} // namespace dcapture

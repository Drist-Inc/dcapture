#pragma once

#include "dcapture/frame.hpp"
#include "dcapture/metrics.hpp"
#include "dcapture/types.hpp"

#include <expected>
#include <memory>
#include <optional>
#include <string>

namespace dcapture {

    enum class PollStatus : uint8_t
    {
        Frame,
        NoFrame,
        Paused,
        SecureDesktop,
        DeviceLost,
        Ended,
        Failed,
    };

    struct PollResult {
        PollStatus status = PollStatus::NoFrame;
        std::optional<CapturedFrame> frame;
        std::string message;
        bool fell_back_to_cpu = false;
    };

    class CaptureClock {
    public:
        virtual ~CaptureClock() = default;
        [[nodiscard]] virtual TimePoint now() const noexcept = 0;
        [[nodiscard]] virtual int64_t now_us() const noexcept = 0;
    };

    class CaptureWaiter {
    public:
        virtual ~CaptureWaiter() = default;
        // Wait until `deadline` or until `wake()` is signaled.
        // Returns true if woken early by `wake()` or a frame signal, false on deadline timeout.
        virtual bool wait_until(TimePoint deadline) noexcept = 0;
        virtual void wake() noexcept = 0;
    };

    class CaptureBackend {
    public:
        virtual ~CaptureBackend() = default;

        [[nodiscard]] virtual std::string_view name() const noexcept = 0;
        [[nodiscard]] virtual bool is_gpu() const noexcept = 0;
        [[nodiscard]] virtual std::expected<void, std::string> start(const CaptureConfig& config) = 0;
        virtual void stop() noexcept = 0;
        [[nodiscard]] virtual PollResult poll() = 0;
        // Optional wait hook: backends with native frame-arrival events (WGC, PipeWire, SCK)
        // can wake early on frame arrival or `wake()`. Return false to fall back to generic waiter.
        virtual bool wait_for_frame(TimePoint deadline) noexcept {
            (void) deadline;
            return false;
        }
        virtual void wake() noexcept {}
        // Nonblocking cancellation hint safe to call before or concurrently with start()
        // (for example, to abort an interactive Portal or system picker promptly).
        virtual void cancel_start() noexcept {}
        // Request an in-session switch from GPU output to CPU/SHM without restarting the OS session.
        // Returns true if the backend scheduled the transition.
        virtual bool request_cpu_fallback() noexcept { return false; }
        // Optional notification when DemandGate transitions between active and idle.
        virtual void set_active_demand(bool active) noexcept { (void) active; }
        // Optional query for window hidden/minimized/cloaked state.
        [[nodiscard]] virtual bool is_target_hidden() const noexcept { return false; }
        // Optional XDG Portal restore token produced during start().
        [[nodiscard]] virtual std::string restore_token() const { return {}; }
        // Called on the polling thread so damage-driven backends can retry an unpublished update.
        virtual void on_frame_rate_limited() noexcept {}
    };

    [[nodiscard]] std::shared_ptr<CaptureClock> make_steady_clock();
    [[nodiscard]] std::unique_ptr<CaptureWaiter> make_default_waiter();
    [[nodiscard]] std::expected<std::unique_ptr<CaptureBackend>, std::string>
    create_platform_backend(const CaptureConfig& config);

} // namespace dcapture

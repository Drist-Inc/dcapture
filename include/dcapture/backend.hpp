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
        // Optional notification when DemandGate transitions between active and idle.
        virtual void set_active_demand(bool active) noexcept { (void) active; }
        // Optional query for window hidden/minimized/cloaked state.
        [[nodiscard]] virtual bool is_target_hidden() const noexcept { return false; }
        // Optional XDG Portal restore token produced during start().
        [[nodiscard]] virtual std::string restore_token() const { return {}; }
    };

    [[nodiscard]] std::shared_ptr<CaptureClock> make_steady_clock();
    [[nodiscard]] std::unique_ptr<CaptureWaiter> make_default_waiter();
    [[nodiscard]] std::expected<std::unique_ptr<CaptureBackend>, std::string>
    create_platform_backend(const CaptureConfig& config);

} // namespace dcapture

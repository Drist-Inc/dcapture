#pragma once

#include "dcapture/backend.hpp"
#include "dcapture/frame.hpp"
#include "dcapture/metrics.hpp"
#include "dcapture/pacing.hpp"
#include "dcapture/types.hpp"

#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace dcapture {

    struct CaptureCallbacks {
        std::function<void(const CapturedFrame& frame)> on_frame;
        std::function<void(bool paused)> on_paused;
        std::function<void()> on_ended;
        std::function<void(std::string message)> on_error;
        std::function<void(std::string restore_token)> on_restore_token;
    };

    class CaptureSession final {
    public:
        explicit CaptureSession(CaptureCallbacks callbacks);
        // Deterministic constructor for tests: injects custom backend, waiter, and clock.
        CaptureSession(CaptureCallbacks callbacks,
                       std::unique_ptr<CaptureBackend> backend,
                       std::unique_ptr<CaptureWaiter> waiter,
                       std::shared_ptr<CaptureClock> clock);
        ~CaptureSession();

        CaptureSession(const CaptureSession&) = delete;
        CaptureSession& operator=(const CaptureSession&) = delete;

        [[nodiscard]] std::expected<void, std::string> start(const CaptureConfig& config);
        void stop() noexcept;

        void set_demand(DemandState demand) noexcept;
        void set_max_fps(int max_fps) noexcept;
        void request_refresh() noexcept;

        [[nodiscard]] CaptureState state() const noexcept;
        [[nodiscard]] bool paused() const noexcept;
        [[nodiscard]] bool failed() const noexcept;
        [[nodiscard]] CaptureMetrics metrics() const;
        [[nodiscard]] std::string restore_token() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

    [[nodiscard]] bool portal_available() noexcept;
    [[nodiscard]] std::vector<SourceInfo> enumerate_sources(SourceKind kind);
    [[nodiscard]] std::optional<uint32_t> window_process(int64_t window_id);
    [[nodiscard]] std::expected<DesktopThumbnail, std::string>
    capture_thumbnail(SourceKind kind, int64_t source_id, FrameSize max_size);

} // namespace dcapture

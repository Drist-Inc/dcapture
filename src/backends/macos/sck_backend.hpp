#pragma once

#include "dcapture/backend.hpp"
#include "dcapture/types.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace dcapture::macos {

    class PickerCancelToken;

    namespace detail {
        class SckFrames;
        struct StreamResources;

        struct StreamLifecycle {
            enum class Phase : uint8_t { Idle, Starting, Started, Stopping, Stopped };

            std::mutex mutex;
            Phase phase = Phase::Idle;
            bool cancel_requested = false;

            void cancel_start() noexcept {
                {
                    std::scoped_lock lock(mutex);
                    cancel_requested = true;
                }
                start_cv.notify_one();
            }

            // A late completion owns cleanup if the caller already abandoned startup.
            [[nodiscard]] bool finish_start(bool success, std::string error = {}) noexcept {
                std::scoped_lock lock(mutex);
                phase = success ? Phase::Started : Phase::Stopped;
                start_error = std::move(error);
                start_cv.notify_one();
                return cancel_requested;
            }

            [[nodiscard]] std::expected<void, std::string> wait_for_start(Duration timeout) {
                std::unique_lock lock(mutex);
                if (!start_cv.wait_for(lock, timeout, [this] { return cancel_requested || phase != Phase::Starting; })) {
                    cancel_requested = true;
                    return std::unexpected("ScreenCaptureKit did not start in time");
                }
                if (cancel_requested)
                    return std::unexpected("ScreenCaptureKit startup was cancelled");
                if (phase != Phase::Started)
                    return std::unexpected(start_error.empty() ? "ScreenCaptureKit did not start"
                                                               : "ScreenCaptureKit did not start: " + start_error);
                return {};
            }

        private:
            std::condition_variable start_cv;
            std::string start_error;
        };
    }

    class SckCaptureBackend final : public CaptureBackend {
    public:
        SckCaptureBackend();
        ~SckCaptureBackend() override;

        SckCaptureBackend(const SckCaptureBackend&) = delete;
        SckCaptureBackend& operator=(const SckCaptureBackend&) = delete;

        [[nodiscard]] std::string_view name() const noexcept override;
        [[nodiscard]] bool is_gpu() const noexcept override;
        [[nodiscard]] std::expected<void, std::string> start(const CaptureConfig& config) override;
        void cancel_start() noexcept override;
        void stop() noexcept override;
        [[nodiscard]] PollResult poll() override;
        bool wait_for_frame(TimePoint deadline) noexcept override;
        void wake() noexcept override;
        void set_active_demand(bool active) noexcept override;
        [[nodiscard]] bool is_target_hidden() const noexcept override;

    private:
        struct Impl;

        // Protects publication/snapshot of impl_, frames_, active_picker_cancel_, pending_resources_,
        // generation_, and gpu_active_. Never held across blocking SCK calls, picker UI, teardown,
        // or user callbacks.
        mutable std::mutex lifecycle_mutex_;
        uint64_t generation_ = 0;
        bool cancel_before_start_ = false;
        std::shared_ptr<detail::SckFrames> frames_;
        std::shared_ptr<Impl> impl_;
        std::shared_ptr<PickerCancelToken> active_picker_cancel_;
        std::shared_ptr<detail::StreamResources> pending_resources_;

        std::atomic<bool> gpu_active_{false};
        std::atomic<bool> active_demand_{true};
    };

} // namespace dcapture::macos

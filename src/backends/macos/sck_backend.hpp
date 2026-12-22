#pragma once

#include "dcapture/backend.hpp"
#include "dcapture/types.hpp"

#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace dcapture::macos {

    class PickerCancelToken;

    namespace detail {
        class SckFrames;
        struct StreamResources;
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
        std::shared_ptr<detail::SckFrames> frames_;
        std::shared_ptr<Impl> impl_;
        std::shared_ptr<PickerCancelToken> active_picker_cancel_;
        std::shared_ptr<detail::StreamResources> pending_resources_;

        std::atomic<bool> gpu_active_{false};
        std::atomic<bool> active_demand_{true};
    };

} // namespace dcapture::macos

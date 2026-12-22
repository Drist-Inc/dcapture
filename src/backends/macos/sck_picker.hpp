#pragma once

#include "dcapture/types.hpp"

#include <chrono>
#include <expected>
#include <memory>
#include <string>

namespace dcapture::macos {

    struct PickedContentFilter {
        // Retained SCContentFilter* kept alive by a custom deleter calling [filter release].
        std::shared_ptr<void> retained_filter;
        // Best-effort pixel dimensions extracted from SCContentFilter (macOS 14+).
        FrameSize content_size{};

        [[nodiscard]] void* raw_filter() const noexcept { return retained_filter.get(); }
    };

    // Thread-safe cancellation handle for an in-flight system picker request.
    class PickerCancelToken final {
    public:
        PickerCancelToken();
        ~PickerCancelToken();

        PickerCancelToken(const PickerCancelToken&) = delete;
        PickerCancelToken& operator=(const PickerCancelToken&) = delete;

        void cancel() noexcept;
        [[nodiscard]] bool cancelled() const noexcept;

        struct State;
        [[nodiscard]] std::shared_ptr<State> state() const noexcept { return state_; }

    private:
        std::shared_ptr<State> state_;
    };

    constexpr std::chrono::seconds kDefaultPickerTimeout{120};

    [[nodiscard]] bool picker_runtime_available() noexcept;

    // Presents macOS 14+ SCContentSharingPicker on the main queue and waits on the calling worker thread.
    // Must be called from a non-main thread to avoid recursive main-runloop reentrancy deadlocks.
    // Only one picker request may be active per process at a time.
    [[nodiscard]] std::expected<PickedContentFilter, std::string>
    pick_content_filter(SourceKind kind,
                        Duration timeout = kDefaultPickerTimeout,
                        const std::shared_ptr<PickerCancelToken>& cancel_token = nullptr);

} // namespace dcapture::macos

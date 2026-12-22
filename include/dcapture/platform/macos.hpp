#pragma once

#include "dcapture/backend.hpp"
#include "dcapture/types.hpp"

#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace dcapture::macos {

    [[nodiscard]] bool screencapturekit_supported() noexcept;
    [[nodiscard]] bool system_picker_supported() noexcept;
    [[nodiscard]] bool preflight_screen_recording_permission() noexcept;
    [[nodiscard]] std::expected<std::unique_ptr<CaptureBackend>, std::string>
    create_backend(const CaptureConfig& config);
    [[nodiscard]] std::unique_ptr<CaptureWaiter> create_runloop_waiter();
    [[nodiscard]] std::vector<SourceInfo> enumerate_sources(SourceKind kind);
    [[nodiscard]] std::optional<uint32_t> window_process(int64_t window_id);
    [[nodiscard]] std::expected<DesktopThumbnail, std::string>
    capture_thumbnail(SourceKind kind, int64_t source_id, FrameSize max_size);

} // namespace dcapture::macos

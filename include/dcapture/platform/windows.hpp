#pragma once

#include "dcapture/backend.hpp"
#include "dcapture/types.hpp"

#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace dcapture::windows {

    [[nodiscard]] bool wgc_supported() noexcept;
    [[nodiscard]] bool is_secure_desktop_active() noexcept;
    [[nodiscard]] bool is_window_hidden_or_cloaked(int64_t hwnd) noexcept;
    [[nodiscard]] std::expected<std::unique_ptr<CaptureBackend>, std::string>
    create_backend(const CaptureConfig& config);
    [[nodiscard]] std::unique_ptr<CaptureWaiter> create_high_res_waiter();
    [[nodiscard]] std::vector<SourceInfo> enumerate_sources(SourceKind kind);
    [[nodiscard]] std::optional<uint32_t> window_process(int64_t window_id);
    [[nodiscard]] std::expected<DesktopThumbnail, std::string>
    capture_thumbnail(SourceKind kind, int64_t source_id, FrameSize max_size);

} // namespace dcapture::windows

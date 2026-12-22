#pragma once

#include "dcapture/backend.hpp"
#include "dcapture/frame.hpp"
#include "dcapture/types.hpp"

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace dcapture::linux_detail {

    [[nodiscard]] bool x11_runtime_available() noexcept;
    [[nodiscard]] bool x11_display_available() noexcept;

    [[nodiscard]] std::unique_ptr<CaptureBackend> make_x11_backend();

    [[nodiscard]] std::vector<SourceInfo> x11_enumerate_sources(SourceKind kind);
    [[nodiscard]] std::optional<uint32_t> x11_window_process(int64_t window_id);
    [[nodiscard]] std::expected<DesktopThumbnail, std::string>
    x11_capture_thumbnail(SourceKind kind, int64_t source_id, FrameSize max_size);

} // namespace dcapture::linux_detail

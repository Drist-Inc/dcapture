#pragma once

#include "dcapture/backend.hpp"
#include "dcapture/types.hpp"

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace dcapture::linux_platform {

    struct DrmModifierList {
        uint32_t drm_format = 0;
        std::vector<uint64_t> modifiers;
    };

    [[nodiscard]] bool portal_available() noexcept;
    [[nodiscard]] bool pipewire_runtime_available() noexcept;
    [[nodiscard]] bool x11_runtime_available() noexcept;
    [[nodiscard]] std::vector<DrmModifierList> query_drm_modifiers(uint64_t drm_device_id);
    [[nodiscard]] std::expected<std::unique_ptr<CaptureBackend>, std::string>
    create_backend(const CaptureConfig& config);
    [[nodiscard]] std::vector<SourceInfo> enumerate_sources(SourceKind kind);
    [[nodiscard]] std::optional<uint32_t> window_process(int64_t window_id);
    [[nodiscard]] std::expected<DesktopThumbnail, std::string>
    capture_thumbnail(SourceKind kind, int64_t source_id, FrameSize max_size);

} // namespace dcapture::linux_platform

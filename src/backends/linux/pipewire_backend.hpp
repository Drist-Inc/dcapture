#pragma once

#include "dcapture/backend.hpp"
#include "dcapture/platform/linux.hpp"
#include "dcapture/types.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace dcapture::linux_detail {

    [[nodiscard]] bool pipewire_runtime_available() noexcept;

    // Queries supported DRM modifiers via dynamically loaded libEGL.so.1 + libgbm.so.1
    // for XRGB8888 (SPA BGRx), ARGB8888 (SPA BGRA), XBGR8888 (SPA RGBx), ABGR8888 (SPA RGBA)
    // on target_drm_device_id (matching /dev/dri/renderD* st_rdev, falling back to first render node).
    [[nodiscard]] std::vector<linux_platform::DrmModifierList> query_drm_modifiers(uint64_t target_drm_device_id);

    // Authoritative bidirectional mapping between SPA video raw formats and little-endian DRM FourCCs.
    // Returns 0 on unknown format.
    [[nodiscard]] uint32_t drm_fourcc_to_spa_format(uint32_t drm_format) noexcept;
    [[nodiscard]] uint32_t spa_format_to_drm_fourcc(uint32_t spa_format) noexcept;

    [[nodiscard]] std::unique_ptr<CaptureBackend> make_pipewire_backend();

} // namespace dcapture::linux_detail

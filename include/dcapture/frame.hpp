#pragma once

#include "dcapture/types.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace dcapture {

    struct D3d11Surface {
        void* device = nullptr;       // ID3D11Device*
        void* texture = nullptr;      // ID3D11Texture2D*
        uint64_t adapter_luid = 0;
        uint32_t dxgi_format = 0;
        int width = 0;
        int height = 0;
        Rect content{};
        bool is_nv12 = false;
    };

    struct DmaBufPlane {
        int fd = -1;
        uint32_t offset = 0;
        uint32_t stride = 0;
    };

    struct DmaBufSurface {
        uint32_t drm_format = 0;
        uint64_t modifier = 0;
        uint64_t drm_device_id = 0;
        int width = 0;
        int height = 0;
        Rect content{};
        std::array<DmaBufPlane, 4> planes{};
        uint8_t plane_count = 0;
        int acquire_sync_fd = -1; // Explicit sync fd (borrowed until on_gpu_consumed / keep_alive drop)
    };

    struct CvPixelSurface {
        void* pixel_buffer = nullptr; // CVPixelBufferRef
        int width = 0;
        int height = 0;
        Rect content{};
        bool is_nv12_420v = true;
    };

    struct CpuBgraSurface {
        const uint8_t* data = nullptr;
        int stride = 0;
        int width = 0;
        int height = 0;
    };

    using FrameSurface = std::variant<CpuBgraSurface, D3d11Surface, DmaBufSurface, CvPixelSurface>;

    struct CapturedFrame {
        FrameSurface surface{CpuBgraSurface{}};
        FrameTiming timing{};
        ColorSpace color_space = ColorSpace::Srgb;
        uint64_t sequence = 0;
        // Keeps the backing GPU surface, pool slot, WGC frame, PipeWire buffer, or CVPixelBuffer alive.
        std::shared_ptr<const void> keep_alive;
        // Optional early-release hook (primarily Linux PipeWire DMA-BUF explicit sync):
        // caller passes a valid sync_file fd once GPU work reading this surface is submitted.
        // Passing -1 is only safe once GPU reads are complete or equivalent implicit sync is
        // established. Ownership of release_sync_fd transfers to the callback when >= 0, and
        // callers must keep `keep_alive` alive until their release call completes.
        std::function<void(int release_sync_fd)> on_gpu_consumed;

        [[nodiscard]] bool is_gpu() const noexcept {
            return !std::holds_alternative<CpuBgraSurface>(surface);
        }

        [[nodiscard]] FrameSize dimensions() const noexcept;
    };

    struct DesktopThumbnail {
        std::vector<uint8_t> bgra;
        int width = 0;
        int height = 0;
        int stride = 0;
    };

    enum class PreviewMode : uint8_t
    {
        Disabled,
        Remote,
        Bounded,
        FullResolution,
    };

    [[nodiscard]] FrameSize preview_target_size(PreviewMode mode, int source_width, int source_height) noexcept;

} // namespace dcapture

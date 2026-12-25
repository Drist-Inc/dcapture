#pragma once

#include "dcapture/frame.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace dcapture {

    inline constexpr uint32_t kVirtualCameraShmMagic = 0x4D414356u; // "VCAM" (little-endian)
    inline constexpr uint32_t kVirtualCameraShmVersion = 1u;

    inline constexpr std::string_view kDefaultWindowsVirtualCameraShmName = "Local\\DCaptureVirtualCamFrame_v1";
    inline constexpr std::string_view kDefaultMacosVirtualCameraShmName = "/dcapture_vcam_v1";
    inline constexpr std::string_view kWindowsVirtualCameraClsid = "{D4C7A91E-8B2F-4E3A-9C51-7F2B6A4E108D}";

    enum class VirtualCameraPixelFormat : uint32_t
    {
        Bgra32 = 1,
        Bgr24 = 2,
        Yuyv422 = 3,
        Nv12 = 4,
        I420 = 5,
    };

    struct VirtualCameraDevice {
        std::string id;
        std::string label;
        bool ready = false;
    };

    struct VirtualCameraConfig {
        std::string device_id;
        uint32_t width = 720;
        uint32_t height = 576;
        uint32_t fps_num = 25;
        uint32_t fps_den = 1;
        std::string label = "DCapture Virtual Cam";
        std::string shm_name;
        bool keep_aspect = false;
        bool enable_syphon = true;
        std::string syphon_name;
    };

    // ABI-pinned 64-byte shared memory header consumed by Windows DirectShow and
    // macOS CoreMediaIO virtual camera drivers. Writers update frames using a
    // seqlock protocol on `seq` (odd while writing, even when stable).
    struct alignas(8) VirtualCameraSharedHeader {
        uint32_t magic = kVirtualCameraShmMagic;
        uint32_t version = kVirtualCameraShmVersion;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t pix_fmt = 0;
        uint32_t stride = 0;
        uint32_t fps_num = 0;
        uint32_t fps_den = 0;
        uint64_t seq = 0;
        uint64_t timestamp_ns = 0;
        uint32_t active = 0;
        uint32_t reserved[3] = {0, 0, 0};
    };

    static_assert(sizeof(VirtualCameraSharedHeader) == 64, "VirtualCameraSharedHeader must be 64 bytes");
    static_assert(alignof(VirtualCameraSharedHeader) == 8, "VirtualCameraSharedHeader must be 8-byte aligned");
    static_assert(std::is_trivially_copyable_v<VirtualCameraSharedHeader>,
                  "VirtualCameraSharedHeader must be trivially copyable");
    static_assert(std::is_standard_layout_v<VirtualCameraSharedHeader>,
                  "VirtualCameraSharedHeader must be standard layout");
    static_assert(offsetof(VirtualCameraSharedHeader, magic) == 0);
    static_assert(offsetof(VirtualCameraSharedHeader, version) == 4);
    static_assert(offsetof(VirtualCameraSharedHeader, width) == 8);
    static_assert(offsetof(VirtualCameraSharedHeader, height) == 12);
    static_assert(offsetof(VirtualCameraSharedHeader, pix_fmt) == 16);
    static_assert(offsetof(VirtualCameraSharedHeader, stride) == 20);
    static_assert(offsetof(VirtualCameraSharedHeader, fps_num) == 24);
    static_assert(offsetof(VirtualCameraSharedHeader, fps_den) == 28);
    static_assert(offsetof(VirtualCameraSharedHeader, seq) == 32);
    static_assert(offsetof(VirtualCameraSharedHeader, timestamp_ns) == 40);
    static_assert(offsetof(VirtualCameraSharedHeader, active) == 48);
    static_assert(offsetof(VirtualCameraSharedHeader, reserved) == 52);

    // Pixel format conversion and nearest-neighbor scaling helpers (BT.601 studio range).
    // For single-pointer NV12 input, the UV plane immediately follows `src_stride * src_height`
    // with `uv_stride == src_stride`. For single-pointer I420 input, U follows Y and V follows U
    // with `u_stride == v_stride == src_stride / 2`. Use the explicit planar overloads when planes
    // reside in separate buffers or have custom strides.

    [[nodiscard]] bool convert_to_yuyv422(const uint8_t* src,
                                          uint32_t src_stride,
                                          uint32_t src_width,
                                          uint32_t src_height,
                                          VirtualCameraPixelFormat src_fmt,
                                          uint8_t* dst,
                                          uint32_t dst_stride,
                                          uint32_t dst_width,
                                          uint32_t dst_height) noexcept;

    [[nodiscard]] bool convert_nv12_to_yuyv422(const uint8_t* y_plane,
                                               uint32_t y_stride,
                                               const uint8_t* uv_plane,
                                               uint32_t uv_stride,
                                               uint32_t src_width,
                                               uint32_t src_height,
                                               uint8_t* dst,
                                               uint32_t dst_stride,
                                               uint32_t dst_width,
                                               uint32_t dst_height) noexcept;

    [[nodiscard]] bool convert_i420_to_yuyv422(const uint8_t* y_plane,
                                               uint32_t y_stride,
                                               const uint8_t* u_plane,
                                               uint32_t u_stride,
                                               const uint8_t* v_plane,
                                               uint32_t v_stride,
                                               uint32_t src_width,
                                               uint32_t src_height,
                                               uint8_t* dst,
                                               uint32_t dst_stride,
                                               uint32_t dst_width,
                                               uint32_t dst_height) noexcept;

    [[nodiscard]] bool convert_to_bgr24_bottom_up(const uint8_t* src,
                                                  uint32_t src_stride,
                                                  uint32_t src_width,
                                                  uint32_t src_height,
                                                  VirtualCameraPixelFormat src_fmt,
                                                  uint8_t* dst,
                                                  uint32_t dst_stride,
                                                  uint32_t dst_width,
                                                  uint32_t dst_height) noexcept;

    [[nodiscard]] bool convert_nv12_to_bgr24_bottom_up(const uint8_t* y_plane,
                                                       uint32_t y_stride,
                                                       const uint8_t* uv_plane,
                                                       uint32_t uv_stride,
                                                       uint32_t src_width,
                                                       uint32_t src_height,
                                                       uint8_t* dst,
                                                       uint32_t dst_stride,
                                                       uint32_t dst_width,
                                                       uint32_t dst_height) noexcept;

    [[nodiscard]] bool convert_i420_to_bgr24_bottom_up(const uint8_t* y_plane,
                                                       uint32_t y_stride,
                                                       const uint8_t* u_plane,
                                                       uint32_t u_stride,
                                                       const uint8_t* v_plane,
                                                       uint32_t v_stride,
                                                       uint32_t src_width,
                                                       uint32_t src_height,
                                                       uint8_t* dst,
                                                       uint32_t dst_stride,
                                                       uint32_t dst_width,
                                                       uint32_t dst_height) noexcept;

    [[nodiscard]] bool convert_to_bgra32(const uint8_t* src,
                                         uint32_t src_stride,
                                         uint32_t src_width,
                                         uint32_t src_height,
                                         VirtualCameraPixelFormat src_fmt,
                                         uint8_t* dst,
                                         uint32_t dst_stride,
                                         uint32_t dst_width,
                                         uint32_t dst_height) noexcept;

    [[nodiscard]] bool convert_nv12_to_bgra32(const uint8_t* y_plane,
                                              uint32_t y_stride,
                                              const uint8_t* uv_plane,
                                              uint32_t uv_stride,
                                              uint32_t src_width,
                                              uint32_t src_height,
                                              uint8_t* dst,
                                              uint32_t dst_stride,
                                              uint32_t dst_width,
                                              uint32_t dst_height) noexcept;

    [[nodiscard]] bool convert_i420_to_bgra32(const uint8_t* y_plane,
                                              uint32_t y_stride,
                                              const uint8_t* u_plane,
                                              uint32_t u_stride,
                                              const uint8_t* v_plane,
                                              uint32_t v_stride,
                                              uint32_t src_width,
                                              uint32_t src_height,
                                              uint8_t* dst,
                                              uint32_t dst_stride,
                                              uint32_t dst_width,
                                              uint32_t dst_height) noexcept;

    class VirtualCameraSink {
    public:
        VirtualCameraSink();
        ~VirtualCameraSink();

        VirtualCameraSink(const VirtualCameraSink&) = delete;
        VirtualCameraSink& operator=(const VirtualCameraSink&) = delete;
        VirtualCameraSink(VirtualCameraSink&&) noexcept;
        VirtualCameraSink& operator=(VirtualCameraSink&&) noexcept;

        [[nodiscard]] static std::vector<VirtualCameraDevice> enumerate_devices();
        [[nodiscard]] static bool is_system_driver_installed();
        [[nodiscard]] static std::string setup_hint();

        [[nodiscard]] bool open(const VirtualCameraConfig& cfg, std::string* error_out = nullptr);
        void close();

        [[nodiscard]] bool is_open() const noexcept;
        [[nodiscard]] std::string active_device_label() const;
        [[nodiscard]] uint64_t frames_submitted() const noexcept;
        [[nodiscard]] uint64_t frames_delivered() const noexcept;
        [[nodiscard]] bool is_syphon_active() const noexcept;
        [[nodiscard]] uint64_t syphon_frames_published() const noexcept;
        [[nodiscard]] std::string last_error() const;

        bool submit_frame(const uint8_t* data,
                          uint32_t stride,
                          uint32_t width,
                          uint32_t height,
                          VirtualCameraPixelFormat fmt,
                          uint64_t timestamp_ns = 0);

        bool submit_nv12(const uint8_t* y_plane,
                         uint32_t y_stride,
                         const uint8_t* uv_plane,
                         uint32_t uv_stride,
                         uint32_t width,
                         uint32_t height,
                         uint64_t timestamp_ns = 0);

        bool submit_i420(const uint8_t* y_plane,
                         uint32_t y_stride,
                         const uint8_t* u_plane,
                         uint32_t u_stride,
                         const uint8_t* v_plane,
                         uint32_t v_stride,
                         uint32_t width,
                         uint32_t height,
                         uint64_t timestamp_ns = 0);

        // Convenience overload for CPU-backed CapturedFrame (CpuBgraSurface).
        // Returns false for GPU-backed surfaces or empty frames.
        bool submit_frame(const CapturedFrame& frame);

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

} // namespace dcapture

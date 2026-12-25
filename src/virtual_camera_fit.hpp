#pragma once

#include "dcapture/virtual_camera.hpp"

#include <cstdint>

namespace dcapture::detail {

    struct AspectFitRect {
        uint32_t x = 0;
        uint32_t y = 0;
        uint32_t width = 0;
        uint32_t height = 0;

        [[nodiscard]] constexpr bool is_full(uint32_t dst_width, uint32_t dst_height) const noexcept {
            return x == 0 && y == 0 && width == dst_width && height == dst_height;
        }
    };

    [[nodiscard]] AspectFitRect compute_aspect_fit_rect(uint32_t src_width,
                                                        uint32_t src_height,
                                                        uint32_t dst_width,
                                                        uint32_t dst_height,
                                                        bool keep_aspect,
                                                        bool align_x_even) noexcept;

    [[nodiscard]] bool convert_to_yuyv422_ex(const uint8_t* src,
                                             uint32_t src_stride,
                                             uint32_t src_width,
                                             uint32_t src_height,
                                             VirtualCameraPixelFormat src_fmt,
                                             uint8_t* dst,
                                             uint32_t dst_stride,
                                             uint32_t dst_width,
                                             uint32_t dst_height,
                                             bool keep_aspect) noexcept;

    [[nodiscard]] bool convert_nv12_to_yuyv422_ex(const uint8_t* y_plane,
                                                  uint32_t y_stride,
                                                  const uint8_t* uv_plane,
                                                  uint32_t uv_stride,
                                                  uint32_t src_width,
                                                  uint32_t src_height,
                                                  uint8_t* dst,
                                                  uint32_t dst_stride,
                                                  uint32_t dst_width,
                                                  uint32_t dst_height,
                                                  bool keep_aspect) noexcept;

    [[nodiscard]] bool convert_i420_to_yuyv422_ex(const uint8_t* y_plane,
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
                                                  uint32_t dst_height,
                                                  bool keep_aspect) noexcept;

    [[nodiscard]] bool convert_to_bgr24_bottom_up_ex(const uint8_t* src,
                                                     uint32_t src_stride,
                                                     uint32_t src_width,
                                                     uint32_t src_height,
                                                     VirtualCameraPixelFormat src_fmt,
                                                     uint8_t* dst,
                                                     uint32_t dst_stride,
                                                     uint32_t dst_width,
                                                     uint32_t dst_height,
                                                     bool keep_aspect) noexcept;

    [[nodiscard]] bool convert_nv12_to_bgr24_bottom_up_ex(const uint8_t* y_plane,
                                                          uint32_t y_stride,
                                                          const uint8_t* uv_plane,
                                                          uint32_t uv_stride,
                                                          uint32_t src_width,
                                                          uint32_t src_height,
                                                          uint8_t* dst,
                                                          uint32_t dst_stride,
                                                          uint32_t dst_width,
                                                          uint32_t dst_height,
                                                          bool keep_aspect) noexcept;

    [[nodiscard]] bool convert_i420_to_bgr24_bottom_up_ex(const uint8_t* y_plane,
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
                                                          uint32_t dst_height,
                                                          bool keep_aspect) noexcept;

    [[nodiscard]] bool convert_to_bgra32_ex(const uint8_t* src,
                                            uint32_t src_stride,
                                            uint32_t src_width,
                                            uint32_t src_height,
                                            VirtualCameraPixelFormat src_fmt,
                                            uint8_t* dst,
                                            uint32_t dst_stride,
                                            uint32_t dst_width,
                                            uint32_t dst_height,
                                            bool keep_aspect) noexcept;

    [[nodiscard]] bool convert_nv12_to_bgra32_ex(const uint8_t* y_plane,
                                                 uint32_t y_stride,
                                                 const uint8_t* uv_plane,
                                                 uint32_t uv_stride,
                                                 uint32_t src_width,
                                                 uint32_t src_height,
                                                 uint8_t* dst,
                                                 uint32_t dst_stride,
                                                 uint32_t dst_width,
                                                 uint32_t dst_height,
                                                 bool keep_aspect) noexcept;

    [[nodiscard]] bool convert_i420_to_bgra32_ex(const uint8_t* y_plane,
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
                                                 uint32_t dst_height,
                                                 bool keep_aspect) noexcept;

} // namespace dcapture::detail

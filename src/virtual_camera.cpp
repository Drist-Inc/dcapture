#include "dcapture/virtual_camera.hpp"

#include "virtual_camera_fit.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(__linux__) && !defined(__ANDROID__)
#    include <fcntl.h>
#    include <linux/videodev2.h>
#    include <poll.h>
#    include <sys/ioctl.h>
#    include <sys/stat.h>
#    include <unistd.h>
#elif defined(_WIN32)
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    include <windows.h>
#elif defined(__APPLE__)
#    include <dirent.h>
#    include <fcntl.h>
#    include <sys/mman.h>
#    include <sys/stat.h>
#    include <unistd.h>
#    if defined(DCAPTURE_HAVE_SYPHON) && DCAPTURE_HAVE_SYPHON
#        include "backends/macos/syphon_sink.hpp"
#    endif
#endif

namespace dcapture {
    namespace {

        constexpr uint32_t kMaxVcamDimension = static_cast<uint32_t>(kMaxFrameDimension);

        [[nodiscard]] constexpr uint8_t clamp_u8(int32_t v) noexcept {
            if (v <= 0)
                return 0;
            if (v >= 255)
                return 255;
            return static_cast<uint8_t>(v);
        }

        [[nodiscard]] constexpr uint8_t rgb_to_y(int32_t r, int32_t g, int32_t b) noexcept {
            return clamp_u8(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
        }

        [[nodiscard]] constexpr uint8_t rgb_to_u(int32_t r, int32_t g, int32_t b) noexcept {
            return clamp_u8(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
        }

        [[nodiscard]] constexpr uint8_t rgb_to_v(int32_t r, int32_t g, int32_t b) noexcept {
            return clamp_u8(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
        }

        constexpr void yuv_to_bgr(uint8_t y, uint8_t u, uint8_t v, uint8_t& b_out, uint8_t& g_out, uint8_t& r_out) noexcept {
            const int32_t c = static_cast<int32_t>(y) - 16;
            const int32_t d = static_cast<int32_t>(u) - 128;
            const int32_t e = static_cast<int32_t>(v) - 128;
            r_out = clamp_u8((298 * c + 409 * e + 128) >> 8);
            g_out = clamp_u8((298 * c - 100 * d - 208 * e + 128) >> 8);
            b_out = clamp_u8((298 * c + 516 * d + 128) >> 8);
        }

        // Exact pixel-center nearest-neighbor coordinate stepper with zero inner-loop division.
        // Invariant at step k (0 <= k < dst_len):
        //   coord = ((2 * k + 1) * src_len) / (2 * dst_len) in [0, src_len - 1].
        struct CoordStepper {
            uint32_t coord = 0;
            uint32_t rem = 0;
            uint32_t den = 2;
            uint32_t q = 0;
            uint32_t r = 0;

            constexpr CoordStepper(uint32_t src_len, uint32_t dst_len) noexcept
                : coord(src_len / (2u * dst_len)),
                  rem(src_len % (2u * dst_len)),
                  den(2u * dst_len),
                  q(src_len / dst_len),
                  r(2u * (src_len % dst_len)) {}

            constexpr void advance() noexcept {
                coord += q;
                rem += r;
                if (rem >= den) {
                    rem -= den;
                    ++coord;
                }
            }
        };

        [[nodiscard]] constexpr bool valid_dims(uint32_t w, uint32_t h) noexcept {
            return w > 0 && h > 0 && w <= kMaxVcamDimension && h <= kMaxVcamDimension;
        }

        [[nodiscard]] constexpr bool valid_yuyv_dims(uint32_t w, uint32_t h) noexcept {
            return valid_dims(w, h) && (w & 1u) == 0 && w >= 2;
        }

        [[nodiscard]] constexpr bool valid_plane_bytes(uint32_t stride, uint32_t min_stride, uint32_t height) noexcept {
            if (stride < min_stride)
                return false;
            return static_cast<size_t>(stride) <= std::numeric_limits<size_t>::max() / static_cast<size_t>(height);
        }

        [[nodiscard]] constexpr bool checked_packed_nv12_offsets(uint32_t src_stride,
                                                                 uint32_t src_width,
                                                                 uint32_t src_height,
                                                                 size_t& uv_offset_out) noexcept {
            const uint32_t min_stride = (src_width + 1u) & ~1u;
            const uint32_t chroma_h = (src_height + 1u) / 2u;
            if (!valid_plane_bytes(src_stride, min_stride, src_height))
                return false;
            if (!valid_plane_bytes(src_stride, min_stride, chroma_h))
                return false;
            const size_t y_bytes = static_cast<size_t>(src_stride) * src_height;
            const size_t uv_bytes = static_cast<size_t>(src_stride) * chroma_h;
            if (uv_bytes > std::numeric_limits<size_t>::max() - y_bytes)
                return false;
            uv_offset_out = y_bytes;
            return true;
        }

        [[nodiscard]] constexpr bool checked_packed_i420_offsets(uint32_t src_stride,
                                                                 uint32_t src_width,
                                                                 uint32_t src_height,
                                                                 uint32_t& uv_stride_out,
                                                                 size_t& u_offset_out,
                                                                 size_t& v_offset_out) noexcept {
            const uint32_t min_stride = (src_width + 1u) & ~1u;
            const uint32_t chroma_w = (src_width + 1u) / 2u;
            const uint32_t chroma_h = (src_height + 1u) / 2u;
            const uint32_t uv_stride = src_stride / 2u;
            if (!valid_plane_bytes(src_stride, min_stride, src_height))
                return false;
            if (!valid_plane_bytes(uv_stride, chroma_w, chroma_h))
                return false;
            const size_t y_bytes = static_cast<size_t>(src_stride) * src_height;
            const size_t plane_uv_bytes = static_cast<size_t>(uv_stride) * chroma_h;
            if (plane_uv_bytes > std::numeric_limits<size_t>::max() - y_bytes)
                return false;
            const size_t y_plus_u = y_bytes + plane_uv_bytes;
            if (plane_uv_bytes > std::numeric_limits<size_t>::max() - y_plus_u)
                return false;
            uv_stride_out = uv_stride;
            u_offset_out = y_bytes;
            v_offset_out = y_plus_u;
            return true;
        }

        [[nodiscard]] constexpr bool validate_nv12_src(const uint8_t* y_plane,
                                                       uint32_t y_stride,
                                                       const uint8_t* uv_plane,
                                                       uint32_t uv_stride,
                                                       uint32_t src_width,
                                                       uint32_t src_height) noexcept {
            if (!y_plane || !uv_plane || !valid_dims(src_width, src_height))
                return false;
            const uint32_t chroma_w = (src_width + 1u) / 2u;
            const uint32_t chroma_h = (src_height + 1u) / 2u;
            return valid_plane_bytes(y_stride, src_width, src_height)
                && valid_plane_bytes(uv_stride, chroma_w * 2u, chroma_h);
        }

        [[nodiscard]] constexpr bool validate_i420_src(const uint8_t* y_plane,
                                                       uint32_t y_stride,
                                                       const uint8_t* u_plane,
                                                       uint32_t u_stride,
                                                       const uint8_t* v_plane,
                                                       uint32_t v_stride,
                                                       uint32_t src_width,
                                                       uint32_t src_height) noexcept {
            if (!y_plane || !u_plane || !v_plane || !valid_dims(src_width, src_height))
                return false;
            const uint32_t chroma_w = (src_width + 1u) / 2u;
            const uint32_t chroma_h = (src_height + 1u) / 2u;
            return valid_plane_bytes(y_stride, src_width, src_height)
                && valid_plane_bytes(u_stride, chroma_w, chroma_h)
                && valid_plane_bytes(v_stride, chroma_w, chroma_h);
        }

        [[nodiscard]] constexpr bool validate_packed_src(const uint8_t* src,
                                                         uint32_t src_stride,
                                                         uint32_t src_width,
                                                         uint32_t src_height,
                                                         VirtualCameraPixelFormat src_fmt) noexcept {
            if (!src || !valid_dims(src_width, src_height))
                return false;
            switch (src_fmt) {
                case VirtualCameraPixelFormat::Bgra32:
                    return valid_plane_bytes(src_stride, src_width * 4u, src_height);
                case VirtualCameraPixelFormat::Bgr24:
                    return valid_plane_bytes(src_stride, src_width * 3u, src_height);
                case VirtualCameraPixelFormat::Yuyv422:
                    return valid_yuyv_dims(src_width, src_height) && valid_plane_bytes(src_stride, src_width * 2u, src_height);
                case VirtualCameraPixelFormat::Nv12: {
                    size_t uv_offset = 0;
                    return checked_packed_nv12_offsets(src_stride, src_width, src_height, uv_offset);
                }
                case VirtualCameraPixelFormat::I420: {
                    uint32_t uv_stride = 0;
                    size_t u_offset = 0;
                    size_t v_offset = 0;
                    return checked_packed_i420_offsets(src_stride, src_width, src_height, uv_stride, u_offset, v_offset);
                }
            }
            return false;
        }

        void fill_black_yuyv422(uint8_t* dst, uint32_t dst_stride, uint32_t dst_width, uint32_t dst_height) noexcept {
            for (uint32_t y = 0; y < dst_height; ++y) {
                uint8_t* row = dst + static_cast<size_t>(y) * dst_stride;
                for (uint32_t x = 0; x < dst_width; x += 2) {
                    uint8_t* out = row + static_cast<size_t>(x) * 2u;
                    out[0] = 16u;
                    out[1] = 128u;
                    out[2] = 16u;
                    out[3] = 128u;
                }
            }
        }

        void fill_black_bgr24(uint8_t* dst, uint32_t dst_stride, uint32_t dst_width, uint32_t dst_height) noexcept {
            const size_t row_bytes = static_cast<size_t>(dst_width) * 3u;
            for (uint32_t y = 0; y < dst_height; ++y) {
                std::memset(dst + static_cast<size_t>(y) * dst_stride, 0, row_bytes);
            }
        }

        void fill_black_bgra32(uint8_t* dst, uint32_t dst_stride, uint32_t dst_width, uint32_t dst_height) noexcept {
            for (uint32_t y = 0; y < dst_height; ++y) {
                uint8_t* row = dst + static_cast<size_t>(y) * dst_stride;
                for (uint32_t x = 0; x < dst_width; ++x) {
                    uint8_t* px = row + static_cast<size_t>(x) * 4u;
                    px[0] = 0u;
                    px[1] = 0u;
                    px[2] = 0u;
                    px[3] = 255u;
                }
            }
        }

        template <uint32_t SrcBpp>
        void convert_rgbx_to_yuyv_impl(const uint8_t* src,
                                       uint32_t src_stride,
                                       uint32_t src_width,
                                       uint32_t src_height,
                                       uint8_t* dst,
                                       uint32_t dst_stride,
                                       uint32_t dst_width,
                                       uint32_t dst_height) noexcept {
            const bool same_size = (src_width == dst_width && src_height == dst_height);
            CoordStepper y_step(src_height, dst_height);
            for (uint32_t dy = 0; dy < dst_height; ++dy) {
                const uint32_t sy = same_size ? dy : y_step.coord;
                const uint8_t* srow = src + static_cast<size_t>(sy) * src_stride;
                uint8_t* drow = dst + static_cast<size_t>(dy) * dst_stride;

                if (same_size) {
                    for (uint32_t dx = 0; dx < dst_width; dx += 2) {
                        const uint8_t* p0 = srow + static_cast<size_t>(dx) * SrcBpp;
                        const uint8_t* p1 = p0 + SrcBpp;
                        const int32_t b0 = p0[0], g0 = p0[1], r0 = p0[2];
                        const int32_t b1 = p1[0], g1 = p1[1], r1 = p1[2];
                        const int32_t rb = (b0 + b1 + 1) >> 1;
                        const int32_t rg = (g0 + g1 + 1) >> 1;
                        const int32_t rr = (r0 + r1 + 1) >> 1;
                        uint8_t* out = drow + static_cast<size_t>(dx) * 2u;
                        out[0] = rgb_to_y(r0, g0, b0);
                        out[1] = rgb_to_u(rr, rg, rb);
                        out[2] = rgb_to_y(r1, g1, b1);
                        out[3] = rgb_to_v(rr, rg, rb);
                    }
                } else {
                    CoordStepper x_step(src_width, dst_width);
                    for (uint32_t dx = 0; dx < dst_width; dx += 2) {
                        const uint32_t sx0 = x_step.coord;
                        x_step.advance();
                        const uint32_t sx1 = x_step.coord;
                        x_step.advance();
                        const uint8_t* p0 = srow + static_cast<size_t>(sx0) * SrcBpp;
                        const uint8_t* p1 = srow + static_cast<size_t>(sx1) * SrcBpp;
                        const int32_t b0 = p0[0], g0 = p0[1], r0 = p0[2];
                        const int32_t b1 = p1[0], g1 = p1[1], r1 = p1[2];
                        const int32_t rb = (b0 + b1 + 1) >> 1;
                        const int32_t rg = (g0 + g1 + 1) >> 1;
                        const int32_t rr = (r0 + r1 + 1) >> 1;
                        uint8_t* out = drow + static_cast<size_t>(dx) * 2u;
                        out[0] = rgb_to_y(r0, g0, b0);
                        out[1] = rgb_to_u(rr, rg, rb);
                        out[2] = rgb_to_y(r1, g1, b1);
                        out[3] = rgb_to_v(rr, rg, rb);
                    }
                    y_step.advance();
                }
            }
        }

        template <uint32_t DstBpp, bool BottomUp>
        void convert_rgbx_to_rgbx_impl(const uint8_t* src,
                                       uint32_t src_stride,
                                       uint32_t src_width,
                                       uint32_t src_height,
                                       uint32_t src_bpp,
                                       uint8_t* dst,
                                       uint32_t dst_stride,
                                       uint32_t dst_width,
                                       uint32_t dst_height) noexcept {
            const bool same_size = (src_width == dst_width && src_height == dst_height);
            CoordStepper y_step(src_height, dst_height);
            for (uint32_t dy = 0; dy < dst_height; ++dy) {
                const uint32_t sy = same_size ? dy : y_step.coord;
                const uint32_t target_y = BottomUp ? (dst_height - 1u - dy) : dy;
                const uint8_t* srow = src + static_cast<size_t>(sy) * src_stride;
                uint8_t* drow = dst + static_cast<size_t>(target_y) * dst_stride;

                if (same_size && src_bpp == DstBpp) {
                    std::memcpy(drow, srow, static_cast<size_t>(dst_width) * DstBpp);
                } else if (same_size) {
                    for (uint32_t dx = 0; dx < dst_width; ++dx) {
                        const uint8_t* p = srow + static_cast<size_t>(dx) * src_bpp;
                        uint8_t* out = drow + static_cast<size_t>(dx) * DstBpp;
                        out[0] = p[0];
                        out[1] = p[1];
                        out[2] = p[2];
                        if constexpr (DstBpp == 4) {
                            out[3] = (src_bpp == 4) ? p[3] : 255u;
                        }
                    }
                } else {
                    CoordStepper x_step(src_width, dst_width);
                    for (uint32_t dx = 0; dx < dst_width; ++dx) {
                        const uint8_t* p = srow + static_cast<size_t>(x_step.coord) * src_bpp;
                        uint8_t* out = drow + static_cast<size_t>(dx) * DstBpp;
                        out[0] = p[0];
                        out[1] = p[1];
                        out[2] = p[2];
                        if constexpr (DstBpp == 4) {
                            out[3] = (src_bpp == 4) ? p[3] : 255u;
                        }
                        x_step.advance();
                    }
                    y_step.advance();
                }
            }
        }

        template <uint32_t DstBpp, bool BottomUp>
        void convert_yuyv_to_rgbx_impl(const uint8_t* src,
                                       uint32_t src_stride,
                                       uint32_t src_width,
                                       uint32_t src_height,
                                       uint8_t* dst,
                                       uint32_t dst_stride,
                                       uint32_t dst_width,
                                       uint32_t dst_height) noexcept {
            const bool same_size = (src_width == dst_width && src_height == dst_height);
            CoordStepper y_step(src_height, dst_height);
            for (uint32_t dy = 0; dy < dst_height; ++dy) {
                const uint32_t sy = same_size ? dy : y_step.coord;
                const uint32_t target_y = BottomUp ? (dst_height - 1u - dy) : dy;
                const uint8_t* srow = src + static_cast<size_t>(sy) * src_stride;
                uint8_t* drow = dst + static_cast<size_t>(target_y) * dst_stride;

                if (same_size) {
                    for (uint32_t dx = 0; dx < dst_width; dx += 2) {
                        const uint8_t* macro = srow + static_cast<size_t>(dx) * 2u;
                        const uint8_t y0 = macro[0];
                        const uint8_t u = macro[1];
                        const uint8_t y1 = macro[2];
                        const uint8_t v = macro[3];
                        uint8_t* out0 = drow + static_cast<size_t>(dx) * DstBpp;
                        yuv_to_bgr(y0, u, v, out0[0], out0[1], out0[2]);
                        if constexpr (DstBpp == 4)
                            out0[3] = 255u;
                        uint8_t* out1 = out0 + DstBpp;
                        yuv_to_bgr(y1, u, v, out1[0], out1[1], out1[2]);
                        if constexpr (DstBpp == 4)
                            out1[3] = 255u;
                    }
                } else {
                    CoordStepper x_step(src_width, dst_width);
                    for (uint32_t dx = 0; dx < dst_width; ++dx) {
                        const uint32_t sx = x_step.coord;
                        const uint8_t* macro = srow + static_cast<size_t>(sx & ~1u) * 2u;
                        const uint8_t y = (sx & 1u) ? macro[2] : macro[0];
                        const uint8_t u = macro[1];
                        const uint8_t v = macro[3];
                        uint8_t* out = drow + static_cast<size_t>(dx) * DstBpp;
                        yuv_to_bgr(y, u, v, out[0], out[1], out[2]);
                        if constexpr (DstBpp == 4)
                            out[3] = 255u;
                        x_step.advance();
                    }
                    y_step.advance();
                }
            }
        }

        template <uint32_t DstBpp, bool BottomUp>
        void convert_nv12_to_rgbx_impl(const uint8_t* y_plane,
                                       uint32_t y_stride,
                                       const uint8_t* uv_plane,
                                       uint32_t uv_stride,
                                       uint32_t src_width,
                                       uint32_t src_height,
                                       uint8_t* dst,
                                       uint32_t dst_stride,
                                       uint32_t dst_width,
                                       uint32_t dst_height) noexcept {
            const bool same_size = (src_width == dst_width && src_height == dst_height);
            CoordStepper y_step(src_height, dst_height);
            for (uint32_t dy = 0; dy < dst_height; ++dy) {
                const uint32_t sy = same_size ? dy : y_step.coord;
                const uint32_t target_y = BottomUp ? (dst_height - 1u - dy) : dy;
                const uint8_t* yrow = y_plane + static_cast<size_t>(sy) * y_stride;
                const uint8_t* uvrow = uv_plane + static_cast<size_t>(sy >> 1) * uv_stride;
                uint8_t* drow = dst + static_cast<size_t>(target_y) * dst_stride;

                if (same_size) {
                    for (uint32_t dx = 0; dx < dst_width; ++dx) {
                        const uint8_t* uv = uvrow + static_cast<size_t>(dx >> 1) * 2u;
                        uint8_t* out = drow + static_cast<size_t>(dx) * DstBpp;
                        yuv_to_bgr(yrow[dx], uv[0], uv[1], out[0], out[1], out[2]);
                        if constexpr (DstBpp == 4)
                            out[3] = 255u;
                    }
                } else {
                    CoordStepper x_step(src_width, dst_width);
                    for (uint32_t dx = 0; dx < dst_width; ++dx) {
                        const uint32_t sx = x_step.coord;
                        const uint8_t* uv = uvrow + static_cast<size_t>(sx >> 1) * 2u;
                        uint8_t* out = drow + static_cast<size_t>(dx) * DstBpp;
                        yuv_to_bgr(yrow[sx], uv[0], uv[1], out[0], out[1], out[2]);
                        if constexpr (DstBpp == 4)
                            out[3] = 255u;
                        x_step.advance();
                    }
                    y_step.advance();
                }
            }
        }

        template <uint32_t DstBpp, bool BottomUp>
        void convert_i420_to_rgbx_impl(const uint8_t* y_plane,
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
                                       uint32_t dst_height) noexcept {
            const bool same_size = (src_width == dst_width && src_height == dst_height);
            CoordStepper y_step(src_height, dst_height);
            for (uint32_t dy = 0; dy < dst_height; ++dy) {
                const uint32_t sy = same_size ? dy : y_step.coord;
                const uint32_t target_y = BottomUp ? (dst_height - 1u - dy) : dy;
                const uint8_t* yrow = y_plane + static_cast<size_t>(sy) * y_stride;
                const uint8_t* urow = u_plane + static_cast<size_t>(sy >> 1) * u_stride;
                const uint8_t* vrow = v_plane + static_cast<size_t>(sy >> 1) * v_stride;
                uint8_t* drow = dst + static_cast<size_t>(target_y) * dst_stride;

                if (same_size) {
                    for (uint32_t dx = 0; dx < dst_width; ++dx) {
                        const uint32_t cx = dx >> 1;
                        uint8_t* out = drow + static_cast<size_t>(dx) * DstBpp;
                        yuv_to_bgr(yrow[dx], urow[cx], vrow[cx], out[0], out[1], out[2]);
                        if constexpr (DstBpp == 4)
                            out[3] = 255u;
                    }
                } else {
                    CoordStepper x_step(src_width, dst_width);
                    for (uint32_t dx = 0; dx < dst_width; ++dx) {
                        const uint32_t sx = x_step.coord;
                        const uint32_t cx = sx >> 1;
                        uint8_t* out = drow + static_cast<size_t>(dx) * DstBpp;
                        yuv_to_bgr(yrow[sx], urow[cx], vrow[cx], out[0], out[1], out[2]);
                        if constexpr (DstBpp == 4)
                            out[3] = 255u;
                        x_step.advance();
                    }
                    y_step.advance();
                }
            }
        }

        void set_error(std::string* error_out, std::string msg) {
            if (error_out)
                *error_out = std::move(msg);
        }

        [[nodiscard]] bool validate_config(const VirtualCameraConfig& cfg, bool require_even_width, std::string* error_out) {
            if (cfg.width < 2 || cfg.height < 2 || cfg.width > kMaxVcamDimension || cfg.height > kMaxVcamDimension) {
                set_error(error_out, "Virtual camera dimensions must be within [2, 16384]");
                return false;
            }
            if (require_even_width && (cfg.width & 1u) != 0) {
                set_error(error_out, "Virtual camera width must be even for YUYV422 output");
                return false;
            }
            if (cfg.fps_num == 0 || cfg.fps_den == 0) {
                set_error(error_out, "Virtual camera frame rate numerator and denominator must be non-zero");
                return false;
            }
            return true;
        }

#if defined(__linux__) && !defined(__ANDROID__)
        [[nodiscard]] bool ascii_contains_ci(std::string_view haystack, std::string_view needle) noexcept {
            if (needle.empty() || needle.size() > haystack.size())
                return false;
            auto lower = [](char c) noexcept -> char {
                return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
            };
            for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
                bool match = true;
                for (size_t j = 0; j < needle.size(); ++j) {
                    if (lower(haystack[i + j]) != lower(needle[j])) {
                        match = false;
                        break;
                    }
                }
                if (match)
                    return true;
            }
            return false;
        }

        [[nodiscard]] std::string cstr_field_to_string(const uint8_t* buf, size_t max_len) {
            size_t len = 0;
            while (len < max_len && buf[len] != 0)
                ++len;
            while (len > 0 && (buf[len - 1] == ' ' || buf[len - 1] == '\t' || buf[len - 1] == '\n' || buf[len - 1] == '\r'))
                --len;
            return std::string(reinterpret_cast<const char*>(buf), len);
        }

        int ioctl_retry(int fd, unsigned long request, void* arg) noexcept {
            int rc = 0;
            do {
                rc = ::ioctl(fd, request, arg);
            } while (rc == -1 && errno == EINTR);
            return rc;
        }
#elif defined(_WIN32)
        [[nodiscard]] std::wstring utf8_to_wide(std::string_view s) {
            if (s.empty())
                return {};
            const int needed = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
            if (needed <= 0)
                return {};
            std::wstring out(static_cast<size_t>(needed), L'\0');
            ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
            return out;
        }
#endif

    } // namespace

    bool convert_nv12_to_yuyv422(const uint8_t* y_plane,
                                 uint32_t y_stride,
                                 const uint8_t* uv_plane,
                                 uint32_t uv_stride,
                                 uint32_t src_width,
                                 uint32_t src_height,
                                 uint8_t* dst,
                                 uint32_t dst_stride,
                                 uint32_t dst_width,
                                 uint32_t dst_height) noexcept {
        if (!dst || !valid_yuyv_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 2u, dst_height))
            return false;
        if (!validate_nv12_src(y_plane, y_stride, uv_plane, uv_stride, src_width, src_height))
            return false;

        const bool same_size = (src_width == dst_width && src_height == dst_height);
        CoordStepper y_step(src_height, dst_height);
        for (uint32_t dy = 0; dy < dst_height; ++dy) {
            const uint32_t sy = same_size ? dy : y_step.coord;
            const uint8_t* yrow = y_plane + static_cast<size_t>(sy) * y_stride;
            const uint8_t* uvrow = uv_plane + static_cast<size_t>(sy >> 1) * uv_stride;
            uint8_t* drow = dst + static_cast<size_t>(dy) * dst_stride;

            if (same_size) {
                for (uint32_t dx = 0; dx < dst_width; dx += 2) {
                    const uint8_t* uv = uvrow + static_cast<size_t>(dx >> 1) * 2u;
                    uint8_t* out = drow + static_cast<size_t>(dx) * 2u;
                    out[0] = yrow[dx];
                    out[1] = uv[0];
                    out[2] = yrow[dx + 1u];
                    out[3] = uv[1];
                }
            } else {
                CoordStepper x_step(src_width, dst_width);
                for (uint32_t dx = 0; dx < dst_width; dx += 2) {
                    const uint32_t sx0 = x_step.coord;
                    x_step.advance();
                    const uint32_t sx1 = x_step.coord;
                    x_step.advance();
                    const uint8_t* uv0 = uvrow + static_cast<size_t>(sx0 >> 1) * 2u;
                    const uint8_t* uv1 = uvrow + static_cast<size_t>(sx1 >> 1) * 2u;
                    uint8_t* out = drow + static_cast<size_t>(dx) * 2u;
                    out[0] = yrow[sx0];
                    out[1] = static_cast<uint8_t>((static_cast<uint32_t>(uv0[0]) + static_cast<uint32_t>(uv1[0]) + 1u) >> 1);
                    out[2] = yrow[sx1];
                    out[3] = static_cast<uint8_t>((static_cast<uint32_t>(uv0[1]) + static_cast<uint32_t>(uv1[1]) + 1u) >> 1);
                }
                y_step.advance();
            }
        }
        return true;
    }

    bool convert_i420_to_yuyv422(const uint8_t* y_plane,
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
                                 uint32_t dst_height) noexcept {
        if (!dst || !valid_yuyv_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 2u, dst_height))
            return false;
        if (!validate_i420_src(y_plane, y_stride, u_plane, u_stride, v_plane, v_stride, src_width, src_height))
            return false;

        const bool same_size = (src_width == dst_width && src_height == dst_height);
        CoordStepper y_step(src_height, dst_height);
        for (uint32_t dy = 0; dy < dst_height; ++dy) {
            const uint32_t sy = same_size ? dy : y_step.coord;
            const uint8_t* yrow = y_plane + static_cast<size_t>(sy) * y_stride;
            const uint8_t* urow = u_plane + static_cast<size_t>(sy >> 1) * u_stride;
            const uint8_t* vrow = v_plane + static_cast<size_t>(sy >> 1) * v_stride;
            uint8_t* drow = dst + static_cast<size_t>(dy) * dst_stride;

            if (same_size) {
                for (uint32_t dx = 0; dx < dst_width; dx += 2) {
                    const uint32_t cx = dx >> 1;
                    uint8_t* out = drow + static_cast<size_t>(dx) * 2u;
                    out[0] = yrow[dx];
                    out[1] = urow[cx];
                    out[2] = yrow[dx + 1u];
                    out[3] = vrow[cx];
                }
            } else {
                CoordStepper x_step(src_width, dst_width);
                for (uint32_t dx = 0; dx < dst_width; dx += 2) {
                    const uint32_t sx0 = x_step.coord;
                    x_step.advance();
                    const uint32_t sx1 = x_step.coord;
                    x_step.advance();
                    const uint32_t cx0 = sx0 >> 1;
                    const uint32_t cx1 = sx1 >> 1;
                    uint8_t* out = drow + static_cast<size_t>(dx) * 2u;
                    out[0] = yrow[sx0];
                    out[1] = static_cast<uint8_t>((static_cast<uint32_t>(urow[cx0]) + static_cast<uint32_t>(urow[cx1]) + 1u) >> 1);
                    out[2] = yrow[sx1];
                    out[3] = static_cast<uint8_t>((static_cast<uint32_t>(vrow[cx0]) + static_cast<uint32_t>(vrow[cx1]) + 1u) >> 1);
                }
                y_step.advance();
            }
        }
        return true;
    }

    bool convert_to_yuyv422(const uint8_t* src,
                            uint32_t src_stride,
                            uint32_t src_width,
                            uint32_t src_height,
                            VirtualCameraPixelFormat src_fmt,
                            uint8_t* dst,
                            uint32_t dst_stride,
                            uint32_t dst_width,
                            uint32_t dst_height) noexcept {
        if (!src || !dst || !valid_dims(src_width, src_height) || !valid_yuyv_dims(dst_width, dst_height))
            return false;
        if (!valid_plane_bytes(dst_stride, dst_width * 2u, dst_height))
            return false;

        switch (src_fmt) {
            case VirtualCameraPixelFormat::Bgra32:
                if (!valid_plane_bytes(src_stride, src_width * 4u, src_height))
                    return false;
                convert_rgbx_to_yuyv_impl<4>(src, src_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
                return true;

            case VirtualCameraPixelFormat::Bgr24:
                if (!valid_plane_bytes(src_stride, src_width * 3u, src_height))
                    return false;
                convert_rgbx_to_yuyv_impl<3>(src, src_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
                return true;

            case VirtualCameraPixelFormat::Yuyv422: {
                if (!valid_yuyv_dims(src_width, src_height) || !valid_plane_bytes(src_stride, src_width * 2u, src_height))
                    return false;
                const bool same_size = (src_width == dst_width && src_height == dst_height);
                if (same_size) {
                    const size_t row_bytes = static_cast<size_t>(dst_width) * 2u;
                    for (uint32_t dy = 0; dy < dst_height; ++dy) {
                        std::memcpy(dst + static_cast<size_t>(dy) * dst_stride,
                                    src + static_cast<size_t>(dy) * src_stride,
                                    row_bytes);
                    }
                    return true;
                }
                CoordStepper y_step(src_height, dst_height);
                for (uint32_t dy = 0; dy < dst_height; ++dy) {
                    const uint8_t* srow = src + static_cast<size_t>(y_step.coord) * src_stride;
                    uint8_t* drow = dst + static_cast<size_t>(dy) * dst_stride;
                    CoordStepper x_step(src_width, dst_width);
                    for (uint32_t dx = 0; dx < dst_width; dx += 2) {
                        const uint32_t sx0 = x_step.coord;
                        x_step.advance();
                        const uint32_t sx1 = x_step.coord;
                        x_step.advance();
                        const uint8_t* m0 = srow + static_cast<size_t>(sx0 & ~1u) * 2u;
                        const uint8_t* m1 = srow + static_cast<size_t>(sx1 & ~1u) * 2u;
                        uint8_t* out = drow + static_cast<size_t>(dx) * 2u;
                        out[0] = (sx0 & 1u) ? m0[2] : m0[0];
                        out[1] = static_cast<uint8_t>((static_cast<uint32_t>(m0[1]) + static_cast<uint32_t>(m1[1]) + 1u) >> 1);
                        out[2] = (sx1 & 1u) ? m1[2] : m1[0];
                        out[3] = static_cast<uint8_t>((static_cast<uint32_t>(m0[3]) + static_cast<uint32_t>(m1[3]) + 1u) >> 1);
                    }
                    y_step.advance();
                }
                return true;
            }

            case VirtualCameraPixelFormat::Nv12: {
                size_t uv_offset = 0;
                if (!checked_packed_nv12_offsets(src_stride, src_width, src_height, uv_offset))
                    return false;
                const uint8_t* uv_plane = src + uv_offset;
                return convert_nv12_to_yuyv422(
                    src, src_stride, uv_plane, src_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
            }

            case VirtualCameraPixelFormat::I420: {
                uint32_t uv_stride = 0;
                size_t u_offset = 0;
                size_t v_offset = 0;
                if (!checked_packed_i420_offsets(src_stride, src_width, src_height, uv_stride, u_offset, v_offset))
                    return false;
                const uint8_t* u_plane = src + u_offset;
                const uint8_t* v_plane = src + v_offset;
                return convert_i420_to_yuyv422(
                    src, src_stride, u_plane, uv_stride, v_plane, uv_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
            }
        }
        return false;
    }

    bool convert_nv12_to_bgr24_bottom_up(const uint8_t* y_plane,
                                         uint32_t y_stride,
                                         const uint8_t* uv_plane,
                                         uint32_t uv_stride,
                                         uint32_t src_width,
                                         uint32_t src_height,
                                         uint8_t* dst,
                                         uint32_t dst_stride,
                                         uint32_t dst_width,
                                         uint32_t dst_height) noexcept {
        if (!dst || !valid_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 3u, dst_height))
            return false;
        if (!validate_nv12_src(y_plane, y_stride, uv_plane, uv_stride, src_width, src_height))
            return false;
        convert_nv12_to_rgbx_impl<3, true>(
            y_plane, y_stride, uv_plane, uv_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
        return true;
    }

    bool convert_i420_to_bgr24_bottom_up(const uint8_t* y_plane,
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
                                         uint32_t dst_height) noexcept {
        if (!dst || !valid_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 3u, dst_height))
            return false;
        if (!validate_i420_src(y_plane, y_stride, u_plane, u_stride, v_plane, v_stride, src_width, src_height))
            return false;
        convert_i420_to_rgbx_impl<3, true>(
            y_plane, y_stride, u_plane, u_stride, v_plane, v_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
        return true;
    }

    bool convert_to_bgr24_bottom_up(const uint8_t* src,
                                    uint32_t src_stride,
                                    uint32_t src_width,
                                    uint32_t src_height,
                                    VirtualCameraPixelFormat src_fmt,
                                    uint8_t* dst,
                                    uint32_t dst_stride,
                                    uint32_t dst_width,
                                    uint32_t dst_height) noexcept {
        if (!src || !dst || !valid_dims(src_width, src_height) || !valid_dims(dst_width, dst_height))
            return false;
        if (!valid_plane_bytes(dst_stride, dst_width * 3u, dst_height))
            return false;

        switch (src_fmt) {
            case VirtualCameraPixelFormat::Bgra32:
                if (!valid_plane_bytes(src_stride, src_width * 4u, src_height))
                    return false;
                convert_rgbx_to_rgbx_impl<3, true>(
                    src, src_stride, src_width, src_height, 4, dst, dst_stride, dst_width, dst_height);
                return true;

            case VirtualCameraPixelFormat::Bgr24:
                if (!valid_plane_bytes(src_stride, src_width * 3u, src_height))
                    return false;
                convert_rgbx_to_rgbx_impl<3, true>(
                    src, src_stride, src_width, src_height, 3, dst, dst_stride, dst_width, dst_height);
                return true;

            case VirtualCameraPixelFormat::Yuyv422:
                if (!valid_yuyv_dims(src_width, src_height) || !valid_plane_bytes(src_stride, src_width * 2u, src_height))
                    return false;
                convert_yuyv_to_rgbx_impl<3, true>(
                    src, src_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
                return true;

            case VirtualCameraPixelFormat::Nv12: {
                size_t uv_offset = 0;
                if (!checked_packed_nv12_offsets(src_stride, src_width, src_height, uv_offset))
                    return false;
                const uint8_t* uv_plane = src + uv_offset;
                return convert_nv12_to_bgr24_bottom_up(
                    src, src_stride, uv_plane, src_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
            }

            case VirtualCameraPixelFormat::I420: {
                uint32_t uv_stride = 0;
                size_t u_offset = 0;
                size_t v_offset = 0;
                if (!checked_packed_i420_offsets(src_stride, src_width, src_height, uv_stride, u_offset, v_offset))
                    return false;
                const uint8_t* u_plane = src + u_offset;
                const uint8_t* v_plane = src + v_offset;
                return convert_i420_to_bgr24_bottom_up(
                    src, src_stride, u_plane, uv_stride, v_plane, uv_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
            }
        }
        return false;
    }

    bool convert_nv12_to_bgra32(const uint8_t* y_plane,
                                uint32_t y_stride,
                                const uint8_t* uv_plane,
                                uint32_t uv_stride,
                                uint32_t src_width,
                                uint32_t src_height,
                                uint8_t* dst,
                                uint32_t dst_stride,
                                uint32_t dst_width,
                                uint32_t dst_height) noexcept {
        if (!dst || !valid_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 4u, dst_height))
            return false;
        if (!validate_nv12_src(y_plane, y_stride, uv_plane, uv_stride, src_width, src_height))
            return false;
        convert_nv12_to_rgbx_impl<4, false>(
            y_plane, y_stride, uv_plane, uv_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
        return true;
    }

    bool convert_i420_to_bgra32(const uint8_t* y_plane,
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
                                uint32_t dst_height) noexcept {
        if (!dst || !valid_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 4u, dst_height))
            return false;
        if (!validate_i420_src(y_plane, y_stride, u_plane, u_stride, v_plane, v_stride, src_width, src_height))
            return false;
        convert_i420_to_rgbx_impl<4, false>(
            y_plane, y_stride, u_plane, u_stride, v_plane, v_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
        return true;
    }

    bool convert_to_bgra32(const uint8_t* src,
                           uint32_t src_stride,
                           uint32_t src_width,
                           uint32_t src_height,
                           VirtualCameraPixelFormat src_fmt,
                           uint8_t* dst,
                           uint32_t dst_stride,
                           uint32_t dst_width,
                           uint32_t dst_height) noexcept {
        if (!src || !dst || !valid_dims(src_width, src_height) || !valid_dims(dst_width, dst_height))
            return false;
        if (!valid_plane_bytes(dst_stride, dst_width * 4u, dst_height))
            return false;

        switch (src_fmt) {
            case VirtualCameraPixelFormat::Bgra32:
                if (!valid_plane_bytes(src_stride, src_width * 4u, src_height))
                    return false;
                convert_rgbx_to_rgbx_impl<4, false>(
                    src, src_stride, src_width, src_height, 4, dst, dst_stride, dst_width, dst_height);
                return true;

            case VirtualCameraPixelFormat::Bgr24:
                if (!valid_plane_bytes(src_stride, src_width * 3u, src_height))
                    return false;
                convert_rgbx_to_rgbx_impl<4, false>(
                    src, src_stride, src_width, src_height, 3, dst, dst_stride, dst_width, dst_height);
                return true;

            case VirtualCameraPixelFormat::Yuyv422:
                if (!valid_yuyv_dims(src_width, src_height) || !valid_plane_bytes(src_stride, src_width * 2u, src_height))
                    return false;
                convert_yuyv_to_rgbx_impl<4, false>(
                    src, src_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
                return true;

            case VirtualCameraPixelFormat::Nv12: {
                size_t uv_offset = 0;
                if (!checked_packed_nv12_offsets(src_stride, src_width, src_height, uv_offset))
                    return false;
                const uint8_t* uv_plane = src + uv_offset;
                return convert_nv12_to_bgra32(
                    src, src_stride, uv_plane, src_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
            }

            case VirtualCameraPixelFormat::I420: {
                uint32_t uv_stride = 0;
                size_t u_offset = 0;
                size_t v_offset = 0;
                if (!checked_packed_i420_offsets(src_stride, src_width, src_height, uv_stride, u_offset, v_offset))
                    return false;
                const uint8_t* u_plane = src + u_offset;
                const uint8_t* v_plane = src + v_offset;
                return convert_i420_to_bgra32(
                    src, src_stride, u_plane, uv_stride, v_plane, uv_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
            }
        }
        return false;
    }

    namespace detail {

        AspectFitRect compute_aspect_fit_rect(uint32_t src_width,
                                              uint32_t src_height,
                                              uint32_t dst_width,
                                              uint32_t dst_height,
                                              bool keep_aspect,
                                              bool align_x_even) noexcept {
            AspectFitRect full{0, 0, dst_width, dst_height};
            if (!keep_aspect || !valid_dims(src_width, src_height) || !valid_dims(dst_width, dst_height))
                return full;

            // Compare src_aspect (src_width / src_height) and dst_aspect (dst_width / dst_height)
            // using exact 64-bit cross-multiplication. Only letterbox/pillarbox when the aspect
            // ratios differ by more than 3% (hi / lo > 1.03).
            const uint64_t lhs = static_cast<uint64_t>(src_width) * dst_height;
            const uint64_t rhs = static_cast<uint64_t>(dst_width) * src_height;
            const uint64_t hi = std::max(lhs, rhs);
            const uint64_t lo = std::min(lhs, rhs);
            if (100u * (hi - lo) <= 3u * lo)
                return full;

            if (lhs > rhs) {
                // Source is wider than destination: letterbox (black bars top and bottom).
                const uint64_t scaled_h = (static_cast<uint64_t>(dst_width) * src_height + (src_width / 2u)) / src_width;
                const uint32_t fit_h = static_cast<uint32_t>(std::clamp<uint64_t>(scaled_h, 1u, dst_height));
                const uint32_t oy = (dst_height - fit_h) / 2u;
                return AspectFitRect{0, oy, dst_width, fit_h};
            }

            // Source is taller than destination: pillarbox (black bars left and right).
            const uint64_t scaled_w = (static_cast<uint64_t>(dst_height) * src_width + (src_height / 2u)) / src_height;
            if (align_x_even) {
                const uint32_t max_even_w = dst_width & ~1u;
                if (max_even_w < 2u)
                    return full;
                const uint64_t rounded_even = (scaled_w + 1u) & ~uint64_t{1u};
                const uint32_t fit_w = static_cast<uint32_t>(std::clamp<uint64_t>(rounded_even, 2u, max_even_w));
                const uint32_t ox = ((dst_width - fit_w) / 2u) & ~1u;
                return AspectFitRect{ox, 0, fit_w, dst_height};
            }

            const uint32_t fit_w = static_cast<uint32_t>(std::clamp<uint64_t>(scaled_w, 1u, dst_width));
            const uint32_t ox = (dst_width - fit_w) / 2u;
            return AspectFitRect{ox, 0, fit_w, dst_height};
        }

        bool convert_to_yuyv422_ex(const uint8_t* src,
                                   uint32_t src_stride,
                                   uint32_t src_width,
                                   uint32_t src_height,
                                   VirtualCameraPixelFormat src_fmt,
                                   uint8_t* dst,
                                   uint32_t dst_stride,
                                   uint32_t dst_width,
                                   uint32_t dst_height,
                                   bool keep_aspect) noexcept {
            if (!keep_aspect) {
                return convert_to_yuyv422(src, src_stride, src_width, src_height, src_fmt, dst, dst_stride, dst_width, dst_height);
            }
            if (!dst || !valid_yuyv_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 2u, dst_height))
                return false;
            if (!validate_packed_src(src, src_stride, src_width, src_height, src_fmt))
                return false;
            const AspectFitRect r = compute_aspect_fit_rect(src_width, src_height, dst_width, dst_height, true, true);
            if (r.is_full(dst_width, dst_height)) {
                return convert_to_yuyv422(src, src_stride, src_width, src_height, src_fmt, dst, dst_stride, dst_width, dst_height);
            }
            fill_black_yuyv422(dst, dst_stride, dst_width, dst_height);
            uint8_t* sub_dst = dst + static_cast<size_t>(r.y) * dst_stride + static_cast<size_t>(r.x) * 2u;
            return convert_to_yuyv422(src, src_stride, src_width, src_height, src_fmt, sub_dst, dst_stride, r.width, r.height);
        }

        bool convert_nv12_to_yuyv422_ex(const uint8_t* y_plane,
                                        uint32_t y_stride,
                                        const uint8_t* uv_plane,
                                        uint32_t uv_stride,
                                        uint32_t src_width,
                                        uint32_t src_height,
                                        uint8_t* dst,
                                        uint32_t dst_stride,
                                        uint32_t dst_width,
                                        uint32_t dst_height,
                                        bool keep_aspect) noexcept {
            if (!keep_aspect) {
                return convert_nv12_to_yuyv422(
                    y_plane, y_stride, uv_plane, uv_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
            }
            if (!dst || !valid_yuyv_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 2u, dst_height))
                return false;
            if (!validate_nv12_src(y_plane, y_stride, uv_plane, uv_stride, src_width, src_height))
                return false;
            const AspectFitRect r = compute_aspect_fit_rect(src_width, src_height, dst_width, dst_height, true, true);
            if (r.is_full(dst_width, dst_height)) {
                return convert_nv12_to_yuyv422(
                    y_plane, y_stride, uv_plane, uv_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
            }
            fill_black_yuyv422(dst, dst_stride, dst_width, dst_height);
            uint8_t* sub_dst = dst + static_cast<size_t>(r.y) * dst_stride + static_cast<size_t>(r.x) * 2u;
            return convert_nv12_to_yuyv422(
                y_plane, y_stride, uv_plane, uv_stride, src_width, src_height, sub_dst, dst_stride, r.width, r.height);
        }

        bool convert_i420_to_yuyv422_ex(const uint8_t* y_plane,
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
                                        bool keep_aspect) noexcept {
            if (!keep_aspect) {
                return convert_i420_to_yuyv422(y_plane,
                                               y_stride,
                                               u_plane,
                                               u_stride,
                                               v_plane,
                                               v_stride,
                                               src_width,
                                               src_height,
                                               dst,
                                               dst_stride,
                                               dst_width,
                                               dst_height);
            }
            if (!dst || !valid_yuyv_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 2u, dst_height))
                return false;
            if (!validate_i420_src(y_plane, y_stride, u_plane, u_stride, v_plane, v_stride, src_width, src_height))
                return false;
            const AspectFitRect r = compute_aspect_fit_rect(src_width, src_height, dst_width, dst_height, true, true);
            if (r.is_full(dst_width, dst_height)) {
                return convert_i420_to_yuyv422(y_plane,
                                               y_stride,
                                               u_plane,
                                               u_stride,
                                               v_plane,
                                               v_stride,
                                               src_width,
                                               src_height,
                                               dst,
                                               dst_stride,
                                               dst_width,
                                               dst_height);
            }
            fill_black_yuyv422(dst, dst_stride, dst_width, dst_height);
            uint8_t* sub_dst = dst + static_cast<size_t>(r.y) * dst_stride + static_cast<size_t>(r.x) * 2u;
            return convert_i420_to_yuyv422(y_plane,
                                           y_stride,
                                           u_plane,
                                           u_stride,
                                           v_plane,
                                           v_stride,
                                           src_width,
                                           src_height,
                                           sub_dst,
                                           dst_stride,
                                           r.width,
                                           r.height);
        }

        bool convert_to_bgr24_bottom_up_ex(const uint8_t* src,
                                           uint32_t src_stride,
                                           uint32_t src_width,
                                           uint32_t src_height,
                                           VirtualCameraPixelFormat src_fmt,
                                           uint8_t* dst,
                                           uint32_t dst_stride,
                                           uint32_t dst_width,
                                           uint32_t dst_height,
                                           bool keep_aspect) noexcept {
            if (!keep_aspect) {
                return convert_to_bgr24_bottom_up(
                    src, src_stride, src_width, src_height, src_fmt, dst, dst_stride, dst_width, dst_height);
            }
            if (!dst || !valid_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 3u, dst_height))
                return false;
            if (!validate_packed_src(src, src_stride, src_width, src_height, src_fmt))
                return false;
            const AspectFitRect r = compute_aspect_fit_rect(src_width, src_height, dst_width, dst_height, true, false);
            if (r.is_full(dst_width, dst_height)) {
                return convert_to_bgr24_bottom_up(
                    src, src_stride, src_width, src_height, src_fmt, dst, dst_stride, dst_width, dst_height);
            }
            fill_black_bgr24(dst, dst_stride, dst_width, dst_height);
            const uint32_t bu_y = dst_height - r.y - r.height;
            uint8_t* sub_dst = dst + static_cast<size_t>(bu_y) * dst_stride + static_cast<size_t>(r.x) * 3u;
            return convert_to_bgr24_bottom_up(
                src, src_stride, src_width, src_height, src_fmt, sub_dst, dst_stride, r.width, r.height);
        }

        bool convert_nv12_to_bgr24_bottom_up_ex(const uint8_t* y_plane,
                                                uint32_t y_stride,
                                                const uint8_t* uv_plane,
                                                uint32_t uv_stride,
                                                uint32_t src_width,
                                                uint32_t src_height,
                                                uint8_t* dst,
                                                uint32_t dst_stride,
                                                uint32_t dst_width,
                                                uint32_t dst_height,
                                                bool keep_aspect) noexcept {
            if (!keep_aspect) {
                return convert_nv12_to_bgr24_bottom_up(
                    y_plane, y_stride, uv_plane, uv_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
            }
            if (!dst || !valid_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 3u, dst_height))
                return false;
            if (!validate_nv12_src(y_plane, y_stride, uv_plane, uv_stride, src_width, src_height))
                return false;
            const AspectFitRect r = compute_aspect_fit_rect(src_width, src_height, dst_width, dst_height, true, false);
            if (r.is_full(dst_width, dst_height)) {
                return convert_nv12_to_bgr24_bottom_up(
                    y_plane, y_stride, uv_plane, uv_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
            }
            fill_black_bgr24(dst, dst_stride, dst_width, dst_height);
            const uint32_t bu_y = dst_height - r.y - r.height;
            uint8_t* sub_dst = dst + static_cast<size_t>(bu_y) * dst_stride + static_cast<size_t>(r.x) * 3u;
            return convert_nv12_to_bgr24_bottom_up(
                y_plane, y_stride, uv_plane, uv_stride, src_width, src_height, sub_dst, dst_stride, r.width, r.height);
        }

        bool convert_i420_to_bgr24_bottom_up_ex(const uint8_t* y_plane,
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
                                                bool keep_aspect) noexcept {
            if (!keep_aspect) {
                return convert_i420_to_bgr24_bottom_up(y_plane,
                                                       y_stride,
                                                       u_plane,
                                                       u_stride,
                                                       v_plane,
                                                       v_stride,
                                                       src_width,
                                                       src_height,
                                                       dst,
                                                       dst_stride,
                                                       dst_width,
                                                       dst_height);
            }
            if (!dst || !valid_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 3u, dst_height))
                return false;
            if (!validate_i420_src(y_plane, y_stride, u_plane, u_stride, v_plane, v_stride, src_width, src_height))
                return false;
            const AspectFitRect r = compute_aspect_fit_rect(src_width, src_height, dst_width, dst_height, true, false);
            if (r.is_full(dst_width, dst_height)) {
                return convert_i420_to_bgr24_bottom_up(y_plane,
                                                       y_stride,
                                                       u_plane,
                                                       u_stride,
                                                       v_plane,
                                                       v_stride,
                                                       src_width,
                                                       src_height,
                                                       dst,
                                                       dst_stride,
                                                       dst_width,
                                                       dst_height);
            }
            fill_black_bgr24(dst, dst_stride, dst_width, dst_height);
            const uint32_t bu_y = dst_height - r.y - r.height;
            uint8_t* sub_dst = dst + static_cast<size_t>(bu_y) * dst_stride + static_cast<size_t>(r.x) * 3u;
            return convert_i420_to_bgr24_bottom_up(y_plane,
                                                   y_stride,
                                                   u_plane,
                                                   u_stride,
                                                   v_plane,
                                                   v_stride,
                                                   src_width,
                                                   src_height,
                                                   sub_dst,
                                                   dst_stride,
                                                   r.width,
                                                   r.height);
        }

        bool convert_to_bgra32_ex(const uint8_t* src,
                                  uint32_t src_stride,
                                  uint32_t src_width,
                                  uint32_t src_height,
                                  VirtualCameraPixelFormat src_fmt,
                                  uint8_t* dst,
                                  uint32_t dst_stride,
                                  uint32_t dst_width,
                                  uint32_t dst_height,
                                  bool keep_aspect) noexcept {
            if (!keep_aspect) {
                return convert_to_bgra32(src, src_stride, src_width, src_height, src_fmt, dst, dst_stride, dst_width, dst_height);
            }
            if (!dst || !valid_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 4u, dst_height))
                return false;
            if (!validate_packed_src(src, src_stride, src_width, src_height, src_fmt))
                return false;
            const AspectFitRect r = compute_aspect_fit_rect(src_width, src_height, dst_width, dst_height, true, false);
            if (r.is_full(dst_width, dst_height)) {
                return convert_to_bgra32(src, src_stride, src_width, src_height, src_fmt, dst, dst_stride, dst_width, dst_height);
            }
            fill_black_bgra32(dst, dst_stride, dst_width, dst_height);
            uint8_t* sub_dst = dst + static_cast<size_t>(r.y) * dst_stride + static_cast<size_t>(r.x) * 4u;
            return convert_to_bgra32(src, src_stride, src_width, src_height, src_fmt, sub_dst, dst_stride, r.width, r.height);
        }

        bool convert_nv12_to_bgra32_ex(const uint8_t* y_plane,
                                       uint32_t y_stride,
                                       const uint8_t* uv_plane,
                                       uint32_t uv_stride,
                                       uint32_t src_width,
                                       uint32_t src_height,
                                       uint8_t* dst,
                                       uint32_t dst_stride,
                                       uint32_t dst_width,
                                       uint32_t dst_height,
                                       bool keep_aspect) noexcept {
            if (!keep_aspect) {
                return convert_nv12_to_bgra32(
                    y_plane, y_stride, uv_plane, uv_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
            }
            if (!dst || !valid_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 4u, dst_height))
                return false;
            if (!validate_nv12_src(y_plane, y_stride, uv_plane, uv_stride, src_width, src_height))
                return false;
            const AspectFitRect r = compute_aspect_fit_rect(src_width, src_height, dst_width, dst_height, true, false);
            if (r.is_full(dst_width, dst_height)) {
                return convert_nv12_to_bgra32(
                    y_plane, y_stride, uv_plane, uv_stride, src_width, src_height, dst, dst_stride, dst_width, dst_height);
            }
            fill_black_bgra32(dst, dst_stride, dst_width, dst_height);
            uint8_t* sub_dst = dst + static_cast<size_t>(r.y) * dst_stride + static_cast<size_t>(r.x) * 4u;
            return convert_nv12_to_bgra32(
                y_plane, y_stride, uv_plane, uv_stride, src_width, src_height, sub_dst, dst_stride, r.width, r.height);
        }

        bool convert_i420_to_bgra32_ex(const uint8_t* y_plane,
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
                                       bool keep_aspect) noexcept {
            if (!keep_aspect) {
                return convert_i420_to_bgra32(y_plane,
                                              y_stride,
                                              u_plane,
                                              u_stride,
                                              v_plane,
                                              v_stride,
                                              src_width,
                                              src_height,
                                              dst,
                                              dst_stride,
                                              dst_width,
                                              dst_height);
            }
            if (!dst || !valid_dims(dst_width, dst_height) || !valid_plane_bytes(dst_stride, dst_width * 4u, dst_height))
                return false;
            if (!validate_i420_src(y_plane, y_stride, u_plane, u_stride, v_plane, v_stride, src_width, src_height))
                return false;
            const AspectFitRect r = compute_aspect_fit_rect(src_width, src_height, dst_width, dst_height, true, false);
            if (r.is_full(dst_width, dst_height)) {
                return convert_i420_to_bgra32(y_plane,
                                              y_stride,
                                              u_plane,
                                              u_stride,
                                              v_plane,
                                              v_stride,
                                              src_width,
                                              src_height,
                                              dst,
                                              dst_stride,
                                              dst_width,
                                              dst_height);
            }
            fill_black_bgra32(dst, dst_stride, dst_width, dst_height);
            uint8_t* sub_dst = dst + static_cast<size_t>(r.y) * dst_stride + static_cast<size_t>(r.x) * 4u;
            return convert_i420_to_bgra32(y_plane,
                                          y_stride,
                                          u_plane,
                                          u_stride,
                                          v_plane,
                                          v_stride,
                                          src_width,
                                          src_height,
                                          sub_dst,
                                          dst_stride,
                                          r.width,
                                          r.height);
        }

    } // namespace detail

    // -------------------------------------------------------------------------
    // Platform-specific VirtualCameraSink::Impl
    // -------------------------------------------------------------------------

#if defined(__linux__) && !defined(__ANDROID__)

    struct VirtualCameraSink::Impl {
        std::atomic<bool> open_{false};
        std::atomic<uint64_t> frames_submitted_{0};
        std::atomic<uint64_t> frames_delivered_{0};

        // Lock ordering: submit_mutex -> queue_mutex (never reversed).
        std::mutex submit_mutex;
        mutable std::mutex queue_mutex;
        std::condition_variable queue_cv;

        int fd = -1;
        uint32_t out_width = 0;
        uint32_t out_height = 0;
        uint32_t out_stride = 0;
        size_t frame_bytes = 0;
        bool keep_aspect = false;
        std::string active_label;
        std::string last_error_msg;

        std::vector<uint8_t> producer_buf;
        std::vector<uint8_t> pending_buf;
        std::vector<uint8_t> writer_buf;
        bool has_pending = false;
        bool stop_requested = false;
        std::thread writer_thread;

        ~Impl() { close(); }

        void record_error(std::string* error_out, std::string msg) {
            {
                std::lock_guard<std::mutex> qlock(queue_mutex);
                last_error_msg = msg;
            }
            set_error(error_out, std::move(msg));
        }

        void close_locked() {
            open_.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> qlock(queue_mutex);
                stop_requested = true;
                has_pending = false;
                active_label.clear();
            }
            queue_cv.notify_all();
            if (writer_thread.joinable())
                writer_thread.join();
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
            producer_buf.clear();
            pending_buf.clear();
            writer_buf.clear();
            out_width = 0;
            out_height = 0;
            out_stride = 0;
            frame_bytes = 0;
            keep_aspect = false;
        }

        void close() {
            std::lock_guard<std::mutex> lock(submit_mutex);
            close_locked();
        }

        void writer_loop() {
            for (;;) {
                {
                    std::unique_lock<std::mutex> qlock(queue_mutex);
                    queue_cv.wait(qlock, [this]() { return stop_requested || has_pending; });
                    if (stop_requested)
                        break;
                    std::swap(writer_buf, pending_buf);
                    has_pending = false;
                }

                size_t written = 0;
                const size_t total = frame_bytes;
                bool write_failed = false;
                int write_errno = 0;
                while (written < total && open_.load(std::memory_order_acquire)) {
                    const ssize_t rc = ::write(fd, writer_buf.data() + written, total - written);
                    if (rc > 0) {
                        written += static_cast<size_t>(rc);
                        continue;
                    }
                    if (rc == 0) {
                        write_failed = true;
                        write_errno = EIO;
                        break;
                    }
                    if (errno == EINTR)
                        continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        pollfd pfd{};
                        pfd.fd = fd;
                        pfd.events = POLLOUT;
                        const int prc = ::poll(&pfd, 1, 50);
                        if (prc < 0 && errno != EINTR) {
                            write_failed = true;
                            write_errno = errno;
                            break;
                        }
                        if (prc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                            write_failed = true;
                            write_errno = EIO;
                            break;
                        }
                        continue;
                    }
                    write_failed = true;
                    write_errno = errno;
                    break;
                }

                if (written == total) {
                    frames_delivered_.fetch_add(1, std::memory_order_relaxed);
                } else if (write_failed) {
                    {
                        std::lock_guard<std::mutex> qlock(queue_mutex);
                        if (last_error_msg.empty())
                            last_error_msg = std::string("V4L2 write failed: ") + std::strerror(write_errno);
                        has_pending = false;
                        stop_requested = true;
                    }
                    open_.store(false, std::memory_order_release);
                    break;
                }
            }
        }

        bool open(const VirtualCameraConfig& cfg, std::string* error_out) {
            std::lock_guard<std::mutex> lock(submit_mutex);
            close_locked();
            {
                std::lock_guard<std::mutex> qlock(queue_mutex);
                last_error_msg.clear();
            }

            std::string validation_err;
            if (!validate_config(cfg, true, &validation_err)) {
                record_error(error_out, std::move(validation_err));
                return false;
            }

            std::string device_path = cfg.device_id;
            if (device_path.empty()) {
                const auto devices = VirtualCameraSink::enumerate_devices();
                for (const auto& dev : devices) {
                    if (dev.ready && !cfg.label.empty() && dev.label == cfg.label) {
                        device_path = dev.id;
                        break;
                    }
                }
                if (device_path.empty()) {
                    for (const auto& dev : devices) {
                        if (dev.ready) {
                            device_path = dev.id;
                            break;
                        }
                    }
                }
                if (device_path.empty()) {
                    record_error(error_out, "No ready V4L2 video output device found. " + VirtualCameraSink::setup_hint());
                    return false;
                }
            }

            const int opened_fd = ::open(device_path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (opened_fd < 0) {
                record_error(error_out, "Failed to open " + device_path + ": " + std::strerror(errno));
                return false;
            }

            v4l2_capability cap{};
            if (ioctl_retry(opened_fd, VIDIOC_QUERYCAP, &cap) != 0) {
                const int err = errno;
                ::close(opened_fd);
                record_error(error_out, "VIDIOC_QUERYCAP failed on " + device_path + ": " + std::strerror(err));
                return false;
            }

            const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
            if ((caps & V4L2_CAP_VIDEO_OUTPUT) == 0) {
                ::close(opened_fd);
                record_error(error_out, device_path + " does not advertise V4L2_CAP_VIDEO_OUTPUT");
                return false;
            }

            v4l2_format fmt{};
            fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
            fmt.fmt.pix.width = cfg.width;
            fmt.fmt.pix.height = cfg.height;
            fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
            fmt.fmt.pix.field = V4L2_FIELD_NONE;
            fmt.fmt.pix.bytesperline = cfg.width * 2u;
            fmt.fmt.pix.sizeimage = cfg.width * cfg.height * 2u;
            fmt.fmt.pix.colorspace = V4L2_COLORSPACE_SMPTE170M;

            if (ioctl_retry(opened_fd, VIDIOC_S_FMT, &fmt) != 0) {
                const int err = errno;
                ::close(opened_fd);
                record_error(error_out, "VIDIOC_S_FMT (YUYV) failed on " + device_path + ": " + std::strerror(err));
                return false;
            }

            if (fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_YUYV || !valid_yuyv_dims(fmt.fmt.pix.width, fmt.fmt.pix.height)) {
                ::close(opened_fd);
                record_error(error_out, "Device rejected YUYV422 output format on " + device_path);
                return false;
            }

            const uint32_t negotiated_w = fmt.fmt.pix.width;
            const uint32_t negotiated_h = fmt.fmt.pix.height;
            const uint32_t negotiated_stride = std::max(fmt.fmt.pix.bytesperline, negotiated_w * 2u);
            if (!valid_plane_bytes(negotiated_stride, negotiated_w * 2u, negotiated_h)) {
                ::close(opened_fd);
                record_error(error_out, "Negotiated V4L2 frame dimensions overflow buffer size");
                return false;
            }
            const size_t min_bytes = static_cast<size_t>(negotiated_stride) * negotiated_h;
            const size_t total_bytes = std::max(min_bytes, static_cast<size_t>(fmt.fmt.pix.sizeimage));

            v4l2_streamparm parm{};
            parm.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
            parm.parm.output.timeperframe.numerator = cfg.fps_den;
            parm.parm.output.timeperframe.denominator = cfg.fps_num;
            (void) ioctl_retry(opened_fd, VIDIOC_S_PARM, &parm);

            std::string card = cstr_field_to_string(cap.card, sizeof(cap.card));
            if (card.empty())
                card = cfg.label.empty() ? device_path : cfg.label;

            fd = opened_fd;
            out_width = negotiated_w;
            out_height = negotiated_h;
            out_stride = negotiated_stride;
            frame_bytes = total_bytes;
            keep_aspect = cfg.keep_aspect;
            producer_buf.assign(total_bytes, 0);
            pending_buf.assign(total_bytes, 0);
            writer_buf.assign(total_bytes, 0);
            frames_submitted_.store(0, std::memory_order_relaxed);
            frames_delivered_.store(0, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> qlock(queue_mutex);
                active_label = std::move(card);
                last_error_msg.clear();
                has_pending = false;
                stop_requested = false;
            }
            open_.store(true, std::memory_order_release);
            writer_thread = std::thread(&Impl::writer_loop, this);
            return true;
        }

        template <typename ConvertFn>
        bool submit_common(ConvertFn&& convert_fn) {
            if (!open_.load(std::memory_order_acquire))
                return false;
            std::lock_guard<std::mutex> lock(submit_mutex);
            if (!open_.load(std::memory_order_acquire))
                return false;
            if (!convert_fn(producer_buf.data(), out_stride, out_width, out_height, keep_aspect))
                return false;
            {
                std::lock_guard<std::mutex> qlock(queue_mutex);
                if (stop_requested)
                    return false;
                std::swap(producer_buf, pending_buf);
                has_pending = true;
            }
            queue_cv.notify_one();
            frames_submitted_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    };

    std::vector<VirtualCameraDevice> VirtualCameraSink::enumerate_devices() {
        std::vector<VirtualCameraDevice> devices;
        for (int idx = 0; idx < 64; ++idx) {
            const std::string path = "/dev/video" + std::to_string(idx);
            bool opened_rw = true;
            int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) {
                opened_rw = false;
                fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
                if (fd < 0)
                    continue;
            }

            v4l2_capability cap{};
            const bool queried = (ioctl_retry(fd, VIDIOC_QUERYCAP, &cap) == 0);
            ::close(fd);
            if (!queried)
                continue;

            const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
            const bool has_output = (caps & V4L2_CAP_VIDEO_OUTPUT) != 0;
            const std::string driver = cstr_field_to_string(cap.driver, sizeof(cap.driver));
            const bool is_loopback = ascii_contains_ci(driver, "v4l2 loopback") || ascii_contains_ci(driver, "v4l2loopback");
            if (!has_output && !is_loopback)
                continue;

            VirtualCameraDevice dev;
            dev.id = path;
            dev.label = cstr_field_to_string(cap.card, sizeof(cap.card));
            if (dev.label.empty())
                dev.label = path;
            dev.ready = opened_rw && has_output;
            devices.push_back(std::move(dev));
        }
        return devices;
    }

    bool VirtualCameraSink::is_system_driver_installed() {
        const auto devices = enumerate_devices();
        for (const auto& dev : devices) {
            if (dev.ready)
                return true;
        }
        return false;
    }

    std::string VirtualCameraSink::setup_hint() {
        return "Install and load v4l2loopback: sudo modprobe v4l2loopback exclusive_caps=1 card_label=\"DCapture Virtual Cam\"";
    }

#elif defined(_WIN32)

    struct VirtualCameraSink::Impl {
        static_assert(alignof(VirtualCameraSharedHeader) >= std::atomic_ref<uint64_t>::required_alignment);
        static_assert((offsetof(VirtualCameraSharedHeader, seq) % std::atomic_ref<uint64_t>::required_alignment) == 0);
        static_assert((offsetof(VirtualCameraSharedHeader, timestamp_ns) % std::atomic_ref<uint64_t>::required_alignment) == 0);
        static_assert((offsetof(VirtualCameraSharedHeader, active) % std::atomic_ref<uint32_t>::required_alignment) == 0);

        std::atomic<bool> open_{false};
        std::atomic<uint64_t> frames_submitted_{0};
        std::atomic<uint64_t> frames_delivered_{0};

        std::mutex submit_mutex;
        mutable std::mutex label_mutex;

        HANDLE mapping = nullptr;
        uint8_t* mapped_view = nullptr;
        size_t mapped_size = 0;
        uint32_t out_width = 0;
        uint32_t out_height = 0;
        uint32_t out_stride = 0;
        uint64_t seq = 0;
        bool keep_aspect = false;
        std::string active_label;
        std::string last_error_msg;

        ~Impl() { close(); }

        void record_error(std::string* error_out, std::string msg) {
            {
                std::lock_guard<std::mutex> llock(label_mutex);
                last_error_msg = msg;
            }
            set_error(error_out, std::move(msg));
        }

        void close_locked() {
            open_.store(false, std::memory_order_release);
            if (mapped_view) {
                auto* hdr = reinterpret_cast<VirtualCameraSharedHeader*>(mapped_view);
                std::atomic_ref<uint32_t>(hdr->active).store(0u, std::memory_order_release);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                ::UnmapViewOfFile(mapped_view);
                mapped_view = nullptr;
            }
            if (mapping) {
                ::CloseHandle(mapping);
                mapping = nullptr;
            }
            mapped_size = 0;
            out_width = 0;
            out_height = 0;
            out_stride = 0;
            seq = 0;
            keep_aspect = false;
            {
                std::lock_guard<std::mutex> llock(label_mutex);
                active_label.clear();
            }
        }

        void close() {
            std::lock_guard<std::mutex> lock(submit_mutex);
            close_locked();
        }

        bool open(const VirtualCameraConfig& cfg, std::string* error_out) {
            std::lock_guard<std::mutex> lock(submit_mutex);
            close_locked();
            {
                std::lock_guard<std::mutex> llock(label_mutex);
                last_error_msg.clear();
            }

            std::string validation_err;
            if (!validate_config(cfg, false, &validation_err)) {
                record_error(error_out, std::move(validation_err));
                return false;
            }

            const uint32_t stride = (cfg.width * 3u + 3u) & ~3u;
            if (!valid_plane_bytes(stride, cfg.width * 3u, cfg.height)) {
                record_error(error_out, "Virtual camera frame size overflow");
                return false;
            }
            const size_t payload_bytes = static_cast<size_t>(stride) * cfg.height;
            if (payload_bytes > std::numeric_limits<size_t>::max() - sizeof(VirtualCameraSharedHeader)) {
                record_error(error_out, "Virtual camera shared memory size overflow");
                return false;
            }
            const size_t total_bytes = sizeof(VirtualCameraSharedHeader) + payload_bytes;

            const std::string shm_utf8 = !cfg.shm_name.empty()
                                             ? cfg.shm_name
                                             : (!cfg.device_id.empty() ? cfg.device_id
                                                                       : std::string(kDefaultWindowsVirtualCameraShmName));
            const std::wstring shm_wide = utf8_to_wide(shm_utf8);
            if (shm_wide.empty()) {
                record_error(error_out, "Invalid virtual camera shared memory name");
                return false;
            }

            const DWORD size_high = static_cast<DWORD>(static_cast<uint64_t>(total_bytes) >> 32);
            const DWORD size_low = static_cast<DWORD>(total_bytes & 0xFFFFFFFFu);
            HANDLE hmap = ::CreateFileMappingW(
                INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, size_high, size_low, shm_wide.c_str());
            if (!hmap) {
                record_error(error_out, "CreateFileMappingW failed with error " + std::to_string(::GetLastError()));
                return false;
            }

            void* view = ::MapViewOfFile(hmap, FILE_MAP_ALL_ACCESS, 0, 0, total_bytes);
            if (!view) {
                const DWORD err = ::GetLastError();
                ::CloseHandle(hmap);
                record_error(error_out, "MapViewOfFile failed with error " + std::to_string(err));
                return false;
            }

            auto* hdr = reinterpret_cast<VirtualCameraSharedHeader*>(view);
            VirtualCameraSharedHeader init{};
            init.magic = kVirtualCameraShmMagic;
            init.version = kVirtualCameraShmVersion;
            init.width = cfg.width;
            init.height = cfg.height;
            init.pix_fmt = static_cast<uint32_t>(VirtualCameraPixelFormat::Bgr24);
            init.stride = stride;
            init.fps_num = cfg.fps_num;
            init.fps_den = cfg.fps_den;
            init.seq = 0;
            init.timestamp_ns = 0;
            init.active = 0;
            std::memcpy(hdr, &init, sizeof(init));
            std::memset(static_cast<uint8_t*>(view) + sizeof(VirtualCameraSharedHeader), 0, payload_bytes);
            std::atomic_thread_fence(std::memory_order_release);
            std::atomic_ref<uint32_t>(hdr->active).store(1u, std::memory_order_release);

            mapping = hmap;
            mapped_view = static_cast<uint8_t*>(view);
            mapped_size = total_bytes;
            out_width = cfg.width;
            out_height = cfg.height;
            out_stride = stride;
            seq = 0;
            keep_aspect = cfg.keep_aspect;
            frames_submitted_.store(0, std::memory_order_relaxed);
            frames_delivered_.store(0, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> llock(label_mutex);
                active_label = cfg.label.empty() ? "DCapture Virtual Cam" : cfg.label;
                last_error_msg.clear();
            }
            open_.store(true, std::memory_order_release);
            return true;
        }

        template <typename ConvertFn>
        bool submit_common(uint64_t timestamp_ns, ConvertFn&& convert_fn) {
            if (!open_.load(std::memory_order_acquire))
                return false;
            std::lock_guard<std::mutex> lock(submit_mutex);
            if (!open_.load(std::memory_order_acquire) || !mapped_view)
                return false;

            auto* hdr = reinterpret_cast<VirtualCameraSharedHeader*>(mapped_view);
            uint8_t* payload = mapped_view + sizeof(VirtualCameraSharedHeader);
            std::atomic_ref<uint64_t> seq_ref(hdr->seq);

            // Seqlock write begin (odd sequence number).
            const uint64_t odd_seq = seq + 1u;
            seq_ref.store(odd_seq, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);

            const bool ok = convert_fn(payload, out_stride, out_width, out_height, keep_aspect);
            if (!ok) {
                seq_ref.store(seq, std::memory_order_release);
                return false;
            }

            std::atomic_ref<uint64_t>(hdr->timestamp_ns).store(timestamp_ns, std::memory_order_relaxed);
            seq = odd_seq + 1u;
            seq_ref.store(seq, std::memory_order_release);

            frames_submitted_.fetch_add(1, std::memory_order_relaxed);
            frames_delivered_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    };

    bool VirtualCameraSink::is_system_driver_installed() {
        using RegOpenKeyExWFn = LONG(WINAPI*)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
        using RegCloseKeyFn = LONG(WINAPI*)(HKEY);

        HMODULE advapi = ::LoadLibraryW(L"advapi32.dll");
        if (!advapi)
            return false;

        const FARPROC open_proc = ::GetProcAddress(advapi, "RegOpenKeyExW");
        const FARPROC close_proc = ::GetProcAddress(advapi, "RegCloseKey");
        RegOpenKeyExWFn open_fn = nullptr;
        RegCloseKeyFn close_fn = nullptr;
        static_assert(sizeof(open_fn) == sizeof(open_proc));
        static_assert(sizeof(close_fn) == sizeof(close_proc));
        if (open_proc && close_proc) {
            std::memcpy(&open_fn, &open_proc, sizeof(open_fn));
            std::memcpy(&close_fn, &close_proc, sizeof(close_fn));
        }
        bool installed = false;
        if (open_fn && close_fn) {
            const std::wstring key_path = L"CLSID\\" + utf8_to_wide(kWindowsVirtualCameraClsid) + L"\\InprocServer32";
            HKEY hkey = nullptr;
            if (open_fn(HKEY_CLASSES_ROOT, key_path.c_str(), 0, KEY_READ, &hkey) == ERROR_SUCCESS) {
                installed = true;
                close_fn(hkey);
            }
        }
        ::FreeLibrary(advapi);
        return installed;
    }

    std::vector<VirtualCameraDevice> VirtualCameraSink::enumerate_devices() {
        VirtualCameraDevice dev;
        dev.id = std::string(kDefaultWindowsVirtualCameraShmName);
        dev.label = "DCapture Virtual Cam";
        dev.ready = is_system_driver_installed();
        return {std::move(dev)};
    }

    std::string VirtualCameraSink::setup_hint() {
        return "Register the DCapture Virtual Cam DirectShow filter as Administrator: regsvr32 dcapture_vcam.dll";
    }

#elif defined(__APPLE__)

    struct VirtualCameraSink::Impl {
        static_assert(alignof(VirtualCameraSharedHeader) >= std::atomic_ref<uint64_t>::required_alignment);
        static_assert((offsetof(VirtualCameraSharedHeader, seq) % std::atomic_ref<uint64_t>::required_alignment) == 0);
        static_assert((offsetof(VirtualCameraSharedHeader, timestamp_ns) % std::atomic_ref<uint64_t>::required_alignment) == 0);
        static_assert((offsetof(VirtualCameraSharedHeader, active) % std::atomic_ref<uint32_t>::required_alignment) == 0);

        std::atomic<bool> open_{false};
        std::atomic<uint64_t> frames_submitted_{0};
        std::atomic<uint64_t> frames_delivered_{0};
        std::atomic<bool> syphon_active_{false};
        std::atomic<uint64_t> syphon_frames_published_{0};

        std::mutex submit_mutex;
        mutable std::mutex label_mutex;

        int shm_fd = -1;
        uint8_t* mapped_view = nullptr;
        size_t mapped_size = 0;
        uint32_t out_width = 0;
        uint32_t out_height = 0;
        uint32_t out_stride = 0;
        uint64_t seq = 0;
        bool keep_aspect = false;
        std::string shm_name;
        std::string active_label;
        std::string last_error_msg;
#if defined(DCAPTURE_HAVE_SYPHON) && DCAPTURE_HAVE_SYPHON
        std::unique_ptr<detail::MacSyphonSink> syphon_sink;
#endif

        ~Impl() { close(); }

        void record_error(std::string* error_out, std::string msg) {
            {
                std::lock_guard<std::mutex> llock(label_mutex);
                last_error_msg = msg;
            }
            set_error(error_out, std::move(msg));
        }

        void close_locked() {
            open_.store(false, std::memory_order_release);
            syphon_active_.store(false, std::memory_order_release);
#if defined(DCAPTURE_HAVE_SYPHON) && DCAPTURE_HAVE_SYPHON
            if (syphon_sink) {
                syphon_sink->stop();
                syphon_sink.reset();
            }
#endif
            if (mapped_view && mapped_view != MAP_FAILED) {
                auto* hdr = reinterpret_cast<VirtualCameraSharedHeader*>(mapped_view);
                std::atomic_ref<uint32_t>(hdr->active).store(0u, std::memory_order_release);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                ::munmap(mapped_view, mapped_size);
                mapped_view = nullptr;
            }
            if (shm_fd >= 0) {
                ::close(shm_fd);
                shm_fd = -1;
            }
            if (!shm_name.empty()) {
                ::shm_unlink(shm_name.c_str());
                shm_name.clear();
            }
            mapped_size = 0;
            out_width = 0;
            out_height = 0;
            out_stride = 0;
            seq = 0;
            keep_aspect = false;
            {
                std::lock_guard<std::mutex> llock(label_mutex);
                active_label.clear();
            }
        }

        void close() {
            std::lock_guard<std::mutex> lock(submit_mutex);
            close_locked();
        }

        bool open(const VirtualCameraConfig& cfg, std::string* error_out) {
            std::lock_guard<std::mutex> lock(submit_mutex);
            close_locked();
            {
                std::lock_guard<std::mutex> llock(label_mutex);
                last_error_msg.clear();
            }

            std::string validation_err;
            if (!validate_config(cfg, false, &validation_err)) {
                record_error(error_out, std::move(validation_err));
                return false;
            }

            const uint32_t stride = cfg.width * 4u;
            if (!valid_plane_bytes(stride, cfg.width * 4u, cfg.height)) {
                record_error(error_out, "Virtual camera frame size overflow");
                return false;
            }
            const size_t payload_bytes = static_cast<size_t>(stride) * cfg.height;
            if (payload_bytes > std::numeric_limits<size_t>::max() - sizeof(VirtualCameraSharedHeader)) {
                record_error(error_out, "Virtual camera shared memory size overflow");
                return false;
            }
            const size_t total_bytes = sizeof(VirtualCameraSharedHeader) + payload_bytes;

            std::string name = !cfg.shm_name.empty()
                                   ? cfg.shm_name
                                   : (!cfg.device_id.empty() ? cfg.device_id
                                                             : std::string(kDefaultMacosVirtualCameraShmName));
            if (name.empty() || name[0] != '/')
                name.insert(name.begin(), '/');

            const int fd = ::shm_open(name.c_str(), O_CREAT | O_RDWR, 0666);
            if (fd < 0) {
                record_error(error_out, "shm_open(" + name + ") failed: " + std::strerror(errno));
                return false;
            }

            if (::ftruncate(fd, static_cast<off_t>(total_bytes)) != 0) {
                const int err = errno;
                ::close(fd);
                ::shm_unlink(name.c_str());
                record_error(error_out, "ftruncate(" + name + ") failed: " + std::strerror(err));
                return false;
            }

            void* view = ::mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (view == MAP_FAILED) {
                const int err = errno;
                ::close(fd);
                ::shm_unlink(name.c_str());
                record_error(error_out, "mmap(" + name + ") failed: " + std::strerror(err));
                return false;
            }

            auto* hdr = reinterpret_cast<VirtualCameraSharedHeader*>(view);
            VirtualCameraSharedHeader init{};
            init.magic = kVirtualCameraShmMagic;
            init.version = kVirtualCameraShmVersion;
            init.width = cfg.width;
            init.height = cfg.height;
            init.pix_fmt = static_cast<uint32_t>(VirtualCameraPixelFormat::Bgra32);
            init.stride = stride;
            init.fps_num = cfg.fps_num;
            init.fps_den = cfg.fps_den;
            init.seq = 0;
            init.timestamp_ns = 0;
            init.active = 0;
            std::memcpy(hdr, &init, sizeof(init));
            std::memset(static_cast<uint8_t*>(view) + sizeof(VirtualCameraSharedHeader), 0, payload_bytes);
            std::atomic_thread_fence(std::memory_order_release);
            std::atomic_ref<uint32_t>(hdr->active).store(1u, std::memory_order_release);

            shm_fd = fd;
            mapped_view = static_cast<uint8_t*>(view);
            mapped_size = total_bytes;
            out_width = cfg.width;
            out_height = cfg.height;
            out_stride = stride;
            seq = 0;
            keep_aspect = cfg.keep_aspect;
            shm_name = std::move(name);
            frames_submitted_.store(0, std::memory_order_relaxed);
            frames_delivered_.store(0, std::memory_order_relaxed);
            syphon_active_.store(false, std::memory_order_release);
            syphon_frames_published_.store(0, std::memory_order_relaxed);

            std::string label = cfg.label.empty() ? "DCapture Virtual Cam" : cfg.label;
#if defined(DCAPTURE_HAVE_SYPHON) && DCAPTURE_HAVE_SYPHON
            if (cfg.enable_syphon) {
                const std::string desired_name = !cfg.syphon_name.empty() ? cfg.syphon_name : label;
                auto sink = std::make_unique<detail::MacSyphonSink>();
                if (sink->start(desired_name, nullptr)) {
                    syphon_sink = std::move(sink);
                    syphon_active_.store(true, std::memory_order_release);
                    label = desired_name + " (Syphon)";
                }
            }
#endif
            {
                std::lock_guard<std::mutex> llock(label_mutex);
                active_label = std::move(label);
                last_error_msg.clear();
            }
            open_.store(true, std::memory_order_release);
            return true;
        }

        template <typename ConvertFn>
        bool submit_common(uint64_t timestamp_ns, ConvertFn&& convert_fn) {
            if (!open_.load(std::memory_order_acquire))
                return false;
            std::lock_guard<std::mutex> lock(submit_mutex);
            if (!open_.load(std::memory_order_acquire) || !mapped_view)
                return false;

            auto* hdr = reinterpret_cast<VirtualCameraSharedHeader*>(mapped_view);
            uint8_t* payload = mapped_view + sizeof(VirtualCameraSharedHeader);
            std::atomic_ref<uint64_t> seq_ref(hdr->seq);

            const uint64_t odd_seq = seq + 1u;
            seq_ref.store(odd_seq, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);

            const bool ok = convert_fn(payload, out_stride, out_width, out_height, keep_aspect);
            if (!ok) {
                seq_ref.store(seq, std::memory_order_release);
                return false;
            }

            std::atomic_ref<uint64_t>(hdr->timestamp_ns).store(timestamp_ns, std::memory_order_relaxed);
            seq = odd_seq + 1u;
            seq_ref.store(seq, std::memory_order_release);

#if defined(DCAPTURE_HAVE_SYPHON) && DCAPTURE_HAVE_SYPHON
            if (syphon_sink && syphon_sink->is_running()) {
                if (syphon_sink->publish_bgra32(payload, out_stride, out_width, out_height)) {
                    syphon_frames_published_.store(syphon_sink->frames_published(), std::memory_order_relaxed);
                }
            }
#endif

            frames_submitted_.fetch_add(1, std::memory_order_relaxed);
            frames_delivered_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    };

    bool VirtualCameraSink::is_system_driver_installed() {
        DIR* dir = ::opendir("/Library/SystemExtensions");
        if (!dir)
            return false;
        bool found = false;
        while (const dirent* ent = ::readdir(dir)) {
            if (std::strstr(ent->d_name, "dcapture") != nullptr || std::strstr(ent->d_name, "DCapture") != nullptr) {
                found = true;
                break;
            }
        }
        ::closedir(dir);
        return found;
    }

    std::vector<VirtualCameraDevice> VirtualCameraSink::enumerate_devices() {
        VirtualCameraDevice dev;
        dev.id = std::string(kDefaultMacosVirtualCameraShmName);
#if defined(DCAPTURE_HAVE_SYPHON) && DCAPTURE_HAVE_SYPHON
        dev.label = "DCapture Virtual Cam (Syphon)";
        dev.ready = true;
#else
        dev.label = "DCapture Virtual Cam";
        dev.ready = is_system_driver_installed();
#endif
        return {std::move(dev)};
    }

    std::string VirtualCameraSink::setup_hint() {
        return "Streams directly via built-in macOS Syphon (add a Syphon Client source in OBS Studio), "
               "and also publishes BGRA32 frames to POSIX shared memory (/dcapture_vcam_v1) for the "
               "CoreMediaIO Camera Extension (see extras/vcam_macos/README.md)";
    }

#else

    struct VirtualCameraSink::Impl {
        std::atomic<bool> open_{false};
        std::atomic<uint64_t> frames_submitted_{0};
        std::atomic<uint64_t> frames_delivered_{0};
        mutable std::mutex error_mutex;
        std::string last_error_msg;

        void close() {}
        bool open(const VirtualCameraConfig&, std::string* error_out) {
            std::string msg = "Virtual camera output is not supported on this platform";
            {
                std::lock_guard<std::mutex> lock(error_mutex);
                last_error_msg = msg;
            }
            set_error(error_out, std::move(msg));
            return false;
        }
    };

    std::vector<VirtualCameraDevice> VirtualCameraSink::enumerate_devices() { return {}; }
    bool VirtualCameraSink::is_system_driver_installed() { return false; }
    std::string VirtualCameraSink::setup_hint() {
        return "Virtual camera output is supported on Linux (v4l2loopback), Windows (DirectShow), and macOS (CoreMediaIO)";
    }

#endif

    // -------------------------------------------------------------------------
    // VirtualCameraSink public methods
    // -------------------------------------------------------------------------

    VirtualCameraSink::VirtualCameraSink() : impl_(std::make_unique<Impl>()) {}
    VirtualCameraSink::~VirtualCameraSink() = default;
    VirtualCameraSink::VirtualCameraSink(VirtualCameraSink&&) noexcept = default;
    VirtualCameraSink& VirtualCameraSink::operator=(VirtualCameraSink&&) noexcept = default;

    bool VirtualCameraSink::open(const VirtualCameraConfig& cfg, std::string* error_out) {
        if (!impl_)
            impl_ = std::make_unique<Impl>();
        return impl_->open(cfg, error_out);
    }

    void VirtualCameraSink::close() {
        if (impl_)
            impl_->close();
    }

    bool VirtualCameraSink::is_open() const noexcept {
        return impl_ ? impl_->open_.load(std::memory_order_acquire) : false;
    }

    std::string VirtualCameraSink::active_device_label() const {
        if (!impl_)
            return {};
#if defined(__linux__) && !defined(__ANDROID__)
        std::lock_guard<std::mutex> qlock(impl_->queue_mutex);
        return impl_->active_label;
#elif defined(_WIN32) || defined(__APPLE__)
        std::lock_guard<std::mutex> llock(impl_->label_mutex);
        return impl_->active_label;
#else
        return {};
#endif
    }

    uint64_t VirtualCameraSink::frames_submitted() const noexcept {
        return impl_ ? impl_->frames_submitted_.load(std::memory_order_relaxed) : 0;
    }

    uint64_t VirtualCameraSink::frames_delivered() const noexcept {
        return impl_ ? impl_->frames_delivered_.load(std::memory_order_relaxed) : 0;
    }

    bool VirtualCameraSink::is_syphon_active() const noexcept {
#if defined(__APPLE__)
        return impl_ ? impl_->syphon_active_.load(std::memory_order_acquire) : false;
#else
        return false;
#endif
    }

    uint64_t VirtualCameraSink::syphon_frames_published() const noexcept {
#if defined(__APPLE__)
        return impl_ ? impl_->syphon_frames_published_.load(std::memory_order_relaxed) : 0;
#else
        return 0;
#endif
    }

    std::string VirtualCameraSink::last_error() const {
        if (!impl_)
            return {};
#if defined(__linux__) && !defined(__ANDROID__)
        std::lock_guard<std::mutex> qlock(impl_->queue_mutex);
        return impl_->last_error_msg;
#elif defined(_WIN32) || defined(__APPLE__)
        std::lock_guard<std::mutex> llock(impl_->label_mutex);
        return impl_->last_error_msg;
#else
        std::lock_guard<std::mutex> elock(impl_->error_mutex);
        return impl_->last_error_msg;
#endif
    }

    bool VirtualCameraSink::submit_frame(const uint8_t* data,
                                         uint32_t stride,
                                         uint32_t width,
                                         uint32_t height,
                                         VirtualCameraPixelFormat fmt,
                                         uint64_t timestamp_ns) {
        if (!impl_)
            return false;
#if defined(__linux__) && !defined(__ANDROID__)
        (void) timestamp_ns;
        return impl_->submit_common(
            [&](uint8_t* dst, uint32_t dst_stride, uint32_t dst_w, uint32_t dst_h, bool keep_aspect) noexcept {
                return detail::convert_to_yuyv422_ex(data, stride, width, height, fmt, dst, dst_stride, dst_w, dst_h, keep_aspect);
            });
#elif defined(_WIN32)
        return impl_->submit_common(
            timestamp_ns,
            [&](uint8_t* dst, uint32_t dst_stride, uint32_t dst_w, uint32_t dst_h, bool keep_aspect) noexcept {
                return detail::convert_to_bgr24_bottom_up_ex(
                    data, stride, width, height, fmt, dst, dst_stride, dst_w, dst_h, keep_aspect);
            });
#elif defined(__APPLE__)
        return impl_->submit_common(
            timestamp_ns,
            [&](uint8_t* dst, uint32_t dst_stride, uint32_t dst_w, uint32_t dst_h, bool keep_aspect) noexcept {
                return detail::convert_to_bgra32_ex(data, stride, width, height, fmt, dst, dst_stride, dst_w, dst_h, keep_aspect);
            });
#else
        (void) data;
        (void) stride;
        (void) width;
        (void) height;
        (void) fmt;
        (void) timestamp_ns;
        return false;
#endif
    }

    bool VirtualCameraSink::submit_nv12(const uint8_t* y_plane,
                                        uint32_t y_stride,
                                        const uint8_t* uv_plane,
                                        uint32_t uv_stride,
                                        uint32_t width,
                                        uint32_t height,
                                        uint64_t timestamp_ns) {
        if (!impl_)
            return false;
#if defined(__linux__) && !defined(__ANDROID__)
        (void) timestamp_ns;
        return impl_->submit_common(
            [&](uint8_t* dst, uint32_t dst_stride, uint32_t dst_w, uint32_t dst_h, bool keep_aspect) noexcept {
                return detail::convert_nv12_to_yuyv422_ex(
                    y_plane, y_stride, uv_plane, uv_stride, width, height, dst, dst_stride, dst_w, dst_h, keep_aspect);
            });
#elif defined(_WIN32)
        return impl_->submit_common(
            timestamp_ns,
            [&](uint8_t* dst, uint32_t dst_stride, uint32_t dst_w, uint32_t dst_h, bool keep_aspect) noexcept {
                return detail::convert_nv12_to_bgr24_bottom_up_ex(
                    y_plane, y_stride, uv_plane, uv_stride, width, height, dst, dst_stride, dst_w, dst_h, keep_aspect);
            });
#elif defined(__APPLE__)
        return impl_->submit_common(
            timestamp_ns,
            [&](uint8_t* dst, uint32_t dst_stride, uint32_t dst_w, uint32_t dst_h, bool keep_aspect) noexcept {
                return detail::convert_nv12_to_bgra32_ex(
                    y_plane, y_stride, uv_plane, uv_stride, width, height, dst, dst_stride, dst_w, dst_h, keep_aspect);
            });
#else
        (void) y_plane;
        (void) y_stride;
        (void) uv_plane;
        (void) uv_stride;
        (void) width;
        (void) height;
        (void) timestamp_ns;
        return false;
#endif
    }

    bool VirtualCameraSink::submit_i420(const uint8_t* y_plane,
                                        uint32_t y_stride,
                                        const uint8_t* u_plane,
                                        uint32_t u_stride,
                                        const uint8_t* v_plane,
                                        uint32_t v_stride,
                                        uint32_t width,
                                        uint32_t height,
                                        uint64_t timestamp_ns) {
        if (!impl_)
            return false;
#if defined(__linux__) && !defined(__ANDROID__)
        (void) timestamp_ns;
        return impl_->submit_common(
            [&](uint8_t* dst, uint32_t dst_stride, uint32_t dst_w, uint32_t dst_h, bool keep_aspect) noexcept {
                return detail::convert_i420_to_yuyv422_ex(y_plane,
                                                          y_stride,
                                                          u_plane,
                                                          u_stride,
                                                          v_plane,
                                                          v_stride,
                                                          width,
                                                          height,
                                                          dst,
                                                          dst_stride,
                                                          dst_w,
                                                          dst_h,
                                                          keep_aspect);
            });
#elif defined(_WIN32)
        return impl_->submit_common(
            timestamp_ns,
            [&](uint8_t* dst, uint32_t dst_stride, uint32_t dst_w, uint32_t dst_h, bool keep_aspect) noexcept {
                return detail::convert_i420_to_bgr24_bottom_up_ex(y_plane,
                                                                  y_stride,
                                                                  u_plane,
                                                                  u_stride,
                                                                  v_plane,
                                                                  v_stride,
                                                                  width,
                                                                  height,
                                                                  dst,
                                                                  dst_stride,
                                                                  dst_w,
                                                                  dst_h,
                                                                  keep_aspect);
            });
#elif defined(__APPLE__)
        return impl_->submit_common(
            timestamp_ns,
            [&](uint8_t* dst, uint32_t dst_stride, uint32_t dst_w, uint32_t dst_h, bool keep_aspect) noexcept {
                return detail::convert_i420_to_bgra32_ex(y_plane,
                                                         y_stride,
                                                         u_plane,
                                                         u_stride,
                                                         v_plane,
                                                         v_stride,
                                                         width,
                                                         height,
                                                         dst,
                                                         dst_stride,
                                                         dst_w,
                                                         dst_h,
                                                         keep_aspect);
            });
#else
        (void) y_plane;
        (void) y_stride;
        (void) u_plane;
        (void) u_stride;
        (void) v_plane;
        (void) v_stride;
        (void) width;
        (void) height;
        (void) timestamp_ns;
        return false;
#endif
    }

    bool VirtualCameraSink::submit_frame(const CapturedFrame& frame) {
        const auto* cpu = std::get_if<CpuBgraSurface>(&frame.surface);
        if (!cpu || !cpu->data || cpu->width <= 0 || cpu->height <= 0 || cpu->stride <= 0)
            return false;
        uint64_t ts_ns = 0;
        if (frame.timing.capture_ts_us > 0)
            ts_ns = static_cast<uint64_t>(frame.timing.capture_ts_us) * 1000ULL;
        else if (frame.timing.arrival_ts_us > 0)
            ts_ns = static_cast<uint64_t>(frame.timing.arrival_ts_us) * 1000ULL;
        return submit_frame(cpu->data,
                            static_cast<uint32_t>(cpu->stride),
                            static_cast<uint32_t>(cpu->width),
                            static_cast<uint32_t>(cpu->height),
                            VirtualCameraPixelFormat::Bgra32,
                            ts_ns);
    }

} // namespace dcapture

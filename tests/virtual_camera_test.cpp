#include "dcapture/virtual_camera.hpp"
#include "test_check.hpp"
#include "virtual_camera_fit.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

    using namespace dcapture;

    void expect_near(uint8_t actual, uint8_t expected, int tol) {
        const int diff = std::abs(static_cast<int>(actual) - static_cast<int>(expected));
        DCAPTURE_CHECK(diff <= tol);
    }

    // Reference BT.601 studio-range RGB -> YUV matching virtual_camera.cpp
    uint8_t ref_y(uint8_t r, uint8_t g, uint8_t b) {
        return static_cast<uint8_t>(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
    }
    uint8_t ref_u(uint8_t r, uint8_t g, uint8_t b) {
        return static_cast<uint8_t>(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
    }
    uint8_t ref_v(uint8_t r, uint8_t g, uint8_t b) {
        return static_cast<uint8_t>(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
    }

    void test_shared_header_abi() {
        static_assert(sizeof(VirtualCameraSharedHeader) == 64);
        static_assert(alignof(VirtualCameraSharedHeader) == 8);
        static_assert(std::is_trivially_copyable_v<VirtualCameraSharedHeader>);
        static_assert(std::is_standard_layout_v<VirtualCameraSharedHeader>);

        VirtualCameraSharedHeader hdr{};
        DCAPTURE_CHECK(sizeof(hdr) == 64);
        DCAPTURE_CHECK(hdr.magic == kVirtualCameraShmMagic);
        DCAPTURE_CHECK(hdr.version == kVirtualCameraShmVersion);
        DCAPTURE_CHECK(hdr.active == 0);
        DCAPTURE_CHECK(hdr.seq == 0);
        DCAPTURE_CHECK(hdr.reserved[0] == 0 && hdr.reserved[1] == 0 && hdr.reserved[2] == 0);
    }

    void test_bgra32_and_bgr24_conversions() {
        // 4x2 image: left half pure red (R=255,G=0,B=0), right half pure blue (R=0,G=0,B=255)
        // Row 0 = red/blue, Row 1 = green/white. Use padded stride to verify stride handling.
        constexpr uint32_t w = 4;
        constexpr uint32_t h = 2;
        constexpr uint32_t bgra_stride = w * 4 + 8;
        constexpr uint32_t bgr_stride = w * 3 + 4;
        std::vector<uint8_t> bgra(bgra_stride * h, 0xCC);
        std::vector<uint8_t> bgr(bgr_stride * h, 0xCC);

        auto set_px = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            uint8_t* p4 = bgra.data() + y * bgra_stride + x * 4;
            p4[0] = b;
            p4[1] = g;
            p4[2] = r;
            p4[3] = a;
            uint8_t* p3 = bgr.data() + y * bgr_stride + x * 3;
            p3[0] = b;
            p3[1] = g;
            p3[2] = r;
        };

        // Row 0: (0,0),(1,0)=Red; (2,0),(3,0)=Blue
        set_px(0, 0, 255, 0, 0, 200);
        set_px(1, 0, 255, 0, 0, 200);
        set_px(2, 0, 0, 0, 255, 180);
        set_px(3, 0, 0, 0, 255, 180);
        // Row 1: (0,1),(1,1)=Green; (2,1),(3,1)=White
        set_px(0, 1, 0, 255, 0, 255);
        set_px(1, 1, 0, 255, 0, 255);
        set_px(2, 1, 255, 255, 255, 255);
        set_px(3, 1, 255, 255, 255, 255);

        // 1. BGRA32 -> YUYV422 (1:1 with padded dst stride)
        constexpr uint32_t yuyv_stride = w * 2 + 4;
        std::vector<uint8_t> yuyv_from_bgra(yuyv_stride * h, 0);
        DCAPTURE_CHECK(convert_to_yuyv422(
            bgra.data(), bgra_stride, w, h, VirtualCameraPixelFormat::Bgra32, yuyv_from_bgra.data(), yuyv_stride, w, h));

        // Row 0, pair 0: Red
        DCAPTURE_CHECK(yuyv_from_bgra[0] == ref_y(255, 0, 0));
        DCAPTURE_CHECK(yuyv_from_bgra[1] == ref_u(255, 0, 0));
        DCAPTURE_CHECK(yuyv_from_bgra[2] == ref_y(255, 0, 0));
        DCAPTURE_CHECK(yuyv_from_bgra[3] == ref_v(255, 0, 0));
        // Row 0, pair 1: Blue
        DCAPTURE_CHECK(yuyv_from_bgra[4] == ref_y(0, 0, 255));
        DCAPTURE_CHECK(yuyv_from_bgra[5] == ref_u(0, 0, 255));
        DCAPTURE_CHECK(yuyv_from_bgra[6] == ref_y(0, 0, 255));
        DCAPTURE_CHECK(yuyv_from_bgra[7] == ref_v(0, 0, 255));
        // Row 1, pair 0: Green
        DCAPTURE_CHECK(yuyv_from_bgra[yuyv_stride + 0] == ref_y(0, 255, 0));
        DCAPTURE_CHECK(yuyv_from_bgra[yuyv_stride + 1] == ref_u(0, 255, 0));
        DCAPTURE_CHECK(yuyv_from_bgra[yuyv_stride + 2] == ref_y(0, 255, 0));
        DCAPTURE_CHECK(yuyv_from_bgra[yuyv_stride + 3] == ref_v(0, 255, 0));
        // Row 1, pair 1: White
        DCAPTURE_CHECK(yuyv_from_bgra[yuyv_stride + 4] == 235);
        DCAPTURE_CHECK(yuyv_from_bgra[yuyv_stride + 5] == 128);
        DCAPTURE_CHECK(yuyv_from_bgra[yuyv_stride + 6] == 235);
        DCAPTURE_CHECK(yuyv_from_bgra[yuyv_stride + 7] == 128);

        // 2. BGR24 -> YUYV422 must produce identical YUYV output
        std::vector<uint8_t> yuyv_from_bgr(yuyv_stride * h, 0);
        DCAPTURE_CHECK(convert_to_yuyv422(
            bgr.data(), bgr_stride, w, h, VirtualCameraPixelFormat::Bgr24, yuyv_from_bgr.data(), yuyv_stride, w, h));
        DCAPTURE_CHECK(yuyv_from_bgra == yuyv_from_bgr);

        // 3. BGRA32 -> bottom-up BGR24 (row 0 in src lands on row h-1 in dst)
        std::vector<uint8_t> bgr_bu(bgr_stride * h, 0);
        DCAPTURE_CHECK(convert_to_bgr24_bottom_up(
            bgra.data(), bgra_stride, w, h, VirtualCameraPixelFormat::Bgra32, bgr_bu.data(), bgr_stride, w, h));
        // Bottom-up row 0 corresponds to top-down row 1 (Green at x=0, White at x=2)
        DCAPTURE_CHECK(bgr_bu[0] == 0 && bgr_bu[1] == 255 && bgr_bu[2] == 0);
        DCAPTURE_CHECK(bgr_bu[6] == 255 && bgr_bu[7] == 255 && bgr_bu[8] == 255);
        // Bottom-up row 1 corresponds to top-down row 0 (Red at x=0, Blue at x=2)
        DCAPTURE_CHECK(bgr_bu[bgr_stride + 0] == 0 && bgr_bu[bgr_stride + 1] == 0 && bgr_bu[bgr_stride + 2] == 255);
        DCAPTURE_CHECK(bgr_bu[bgr_stride + 6] == 255 && bgr_bu[bgr_stride + 7] == 0 && bgr_bu[bgr_stride + 8] == 0);

        // 4. BGR24 -> bottom-up BGR24 must match BGRA32 -> bottom-up BGR24
        std::vector<uint8_t> bgr_bu2(bgr_stride * h, 0);
        DCAPTURE_CHECK(convert_to_bgr24_bottom_up(
            bgr.data(), bgr_stride, w, h, VirtualCameraPixelFormat::Bgr24, bgr_bu2.data(), bgr_stride, w, h));
        DCAPTURE_CHECK(bgr_bu == bgr_bu2);

        // 5. BGR24 -> BGRA32 fills alpha with 255; BGRA32 -> BGRA32 preserves alpha
        std::vector<uint8_t> bgra_out(w * 4 * h, 0);
        DCAPTURE_CHECK(convert_to_bgra32(
            bgr.data(), bgr_stride, w, h, VirtualCameraPixelFormat::Bgr24, bgra_out.data(), w * 4, w, h));
        DCAPTURE_CHECK(bgra_out[0] == 0 && bgra_out[1] == 0 && bgra_out[2] == 255 && bgra_out[3] == 255);

        std::vector<uint8_t> bgra_copy(w * 4 * h, 0);
        DCAPTURE_CHECK(convert_to_bgra32(
            bgra.data(), bgra_stride, w, h, VirtualCameraPixelFormat::Bgra32, bgra_copy.data(), w * 4, w, h));
        DCAPTURE_CHECK(bgra_copy[0] == 0 && bgra_copy[1] == 0 && bgra_copy[2] == 255 && bgra_copy[3] == 200);
    }

    void test_yuyv_nv12_i420_conversions() {
        constexpr uint32_t w = 4;
        constexpr uint32_t h = 2;

        // Build YUV test image: left 2x2 = Red, right 2x2 = Blue
        const uint8_t y_red = ref_y(255, 0, 0);
        const uint8_t u_red = ref_u(255, 0, 0);
        const uint8_t v_red = ref_v(255, 0, 0);
        const uint8_t y_blue = ref_y(0, 0, 255);
        const uint8_t u_blue = ref_u(0, 0, 255);
        const uint8_t v_blue = ref_v(0, 0, 255);

        // Expected YUYV (4x2)
        std::vector<uint8_t> yuyv_src(w * 2 * h);
        for (uint32_t row = 0; row < h; ++row) {
            uint8_t* p = yuyv_src.data() + row * w * 2;
            p[0] = y_red;
            p[1] = u_red;
            p[2] = y_red;
            p[3] = v_red;
            p[4] = y_blue;
            p[5] = u_blue;
            p[6] = y_blue;
            p[7] = v_blue;
        }

        // YUYV -> YUYV copy
        std::vector<uint8_t> yuyv_copy(w * 2 * h, 0);
        DCAPTURE_CHECK(convert_to_yuyv422(
            yuyv_src.data(), w * 2, w, h, VirtualCameraPixelFormat::Yuyv422, yuyv_copy.data(), w * 2, w, h));
        DCAPTURE_CHECK(yuyv_copy == yuyv_src);

        // Build NV12 (separate planes with padded strides)
        constexpr uint32_t y_stride = 6;
        constexpr uint32_t uv_stride = 6;
        std::vector<uint8_t> y_plane(y_stride * h, 0xAA);
        std::vector<uint8_t> uv_plane(uv_stride * (h / 2), 0xBB);
        for (uint32_t row = 0; row < h; ++row) {
            y_plane[row * y_stride + 0] = y_red;
            y_plane[row * y_stride + 1] = y_red;
            y_plane[row * y_stride + 2] = y_blue;
            y_plane[row * y_stride + 3] = y_blue;
        }
        uv_plane[0] = u_red;
        uv_plane[1] = v_red;
        uv_plane[2] = u_blue;
        uv_plane[3] = v_blue;

        std::vector<uint8_t> yuyv_from_nv12(w * 2 * h, 0);
        DCAPTURE_CHECK(convert_nv12_to_yuyv422(
            y_plane.data(), y_stride, uv_plane.data(), uv_stride, w, h, yuyv_from_nv12.data(), w * 2, w, h));
        DCAPTURE_CHECK(yuyv_from_nv12 == yuyv_src);

        // Single-buffer packed NV12 via convert_to_yuyv422
        std::vector<uint8_t> nv12_packed(w * h + w * (h / 2), 0);
        for (uint32_t row = 0; row < h; ++row) {
            std::memcpy(nv12_packed.data() + row * w, y_plane.data() + row * y_stride, w);
        }
        std::memcpy(nv12_packed.data() + w * h, uv_plane.data(), w);
        std::vector<uint8_t> yuyv_from_nv12_packed(w * 2 * h, 0);
        DCAPTURE_CHECK(convert_to_yuyv422(
            nv12_packed.data(), w, w, h, VirtualCameraPixelFormat::Nv12, yuyv_from_nv12_packed.data(), w * 2, w, h));
        DCAPTURE_CHECK(yuyv_from_nv12_packed == yuyv_src);

        // Build I420 (separate planes with padded strides)
        constexpr uint32_t u_stride = 4;
        constexpr uint32_t v_stride = 5;
        std::vector<uint8_t> u_plane(u_stride * (h / 2), 0xDD);
        std::vector<uint8_t> v_plane(v_stride * (h / 2), 0xEE);
        u_plane[0] = u_red;
        u_plane[1] = u_blue;
        v_plane[0] = v_red;
        v_plane[1] = v_blue;

        std::vector<uint8_t> yuyv_from_i420(w * 2 * h, 0);
        DCAPTURE_CHECK(convert_i420_to_yuyv422(
            y_plane.data(), y_stride, u_plane.data(), u_stride, v_plane.data(), v_stride, w, h, yuyv_from_i420.data(), w * 2, w, h));
        DCAPTURE_CHECK(yuyv_from_i420 == yuyv_src);

        // Single-buffer packed I420 via convert_to_yuyv422
        std::vector<uint8_t> i420_packed(w * h + (w / 2) * (h / 2) * 2, 0);
        for (uint32_t row = 0; row < h; ++row) {
            std::memcpy(i420_packed.data() + row * w, y_plane.data() + row * y_stride, w);
        }
        i420_packed[w * h + 0] = u_red;
        i420_packed[w * h + 1] = u_blue;
        i420_packed[w * h + 2] = v_red;
        i420_packed[w * h + 3] = v_blue;
        std::vector<uint8_t> yuyv_from_i420_packed(w * 2 * h, 0);
        DCAPTURE_CHECK(convert_to_yuyv422(
            i420_packed.data(), w, w, h, VirtualCameraPixelFormat::I420, yuyv_from_i420_packed.data(), w * 2, w, h));
        DCAPTURE_CHECK(yuyv_from_i420_packed == yuyv_src);

        // Verify YUYV / NV12 / I420 -> bottom-up BGR24 and BGRA32 color accuracy
        std::vector<uint8_t> bgr_yuyv(w * 3 * h, 0);
        std::vector<uint8_t> bgr_nv12(w * 3 * h, 0);
        std::vector<uint8_t> bgr_i420(w * 3 * h, 0);
        DCAPTURE_CHECK(convert_to_bgr24_bottom_up(
            yuyv_src.data(), w * 2, w, h, VirtualCameraPixelFormat::Yuyv422, bgr_yuyv.data(), w * 3, w, h));
        DCAPTURE_CHECK(convert_nv12_to_bgr24_bottom_up(
            y_plane.data(), y_stride, uv_plane.data(), uv_stride, w, h, bgr_nv12.data(), w * 3, w, h));
        DCAPTURE_CHECK(convert_i420_to_bgr24_bottom_up(
            y_plane.data(), y_stride, u_plane.data(), u_stride, v_plane.data(), v_stride, w, h, bgr_i420.data(), w * 3, w, h));
        DCAPTURE_CHECK(bgr_yuyv == bgr_nv12);
        DCAPTURE_CHECK(bgr_yuyv == bgr_i420);
        // Left pixel = Red (B~0, G~0, R~255), Right pixel = Blue (B~255, G~0, R~0)
        expect_near(bgr_yuyv[0], 0, 2);
        expect_near(bgr_yuyv[1], 0, 2);
        expect_near(bgr_yuyv[2], 255, 2);
        expect_near(bgr_yuyv[6], 255, 2);
        expect_near(bgr_yuyv[7], 0, 2);
        expect_near(bgr_yuyv[8], 0, 2);

        std::vector<uint8_t> bgra_yuyv(w * 4 * h, 0);
        std::vector<uint8_t> bgra_nv12(w * 4 * h, 0);
        std::vector<uint8_t> bgra_i420(w * 4 * h, 0);
        DCAPTURE_CHECK(convert_to_bgra32(
            yuyv_src.data(), w * 2, w, h, VirtualCameraPixelFormat::Yuyv422, bgra_yuyv.data(), w * 4, w, h));
        DCAPTURE_CHECK(convert_nv12_to_bgra32(
            y_plane.data(), y_stride, uv_plane.data(), uv_stride, w, h, bgra_nv12.data(), w * 4, w, h));
        DCAPTURE_CHECK(convert_i420_to_bgra32(
            y_plane.data(), y_stride, u_plane.data(), u_stride, v_plane.data(), v_stride, w, h, bgra_i420.data(), w * 4, w, h));
        DCAPTURE_CHECK(bgra_yuyv == bgra_nv12);
        DCAPTURE_CHECK(bgra_yuyv == bgra_i420);
        expect_near(bgra_yuyv[0], 0, 2);
        expect_near(bgra_yuyv[1], 0, 2);
        expect_near(bgra_yuyv[2], 255, 2);
        DCAPTURE_CHECK(bgra_yuyv[3] == 255);
        expect_near(bgra_yuyv[8], 255, 2);
        expect_near(bgra_yuyv[9], 0, 2);
        expect_near(bgra_yuyv[10], 0, 2);
        DCAPTURE_CHECK(bgra_yuyv[11] == 255);
    }

    void test_resizing_all_formats() {
        // 8x4 source divided into 4 quadrants:
        // Top-left = Red, Top-right = Green, Bottom-left = Blue, Bottom-right = White
        constexpr uint32_t sw = 8;
        constexpr uint32_t sh = 4;
        std::vector<uint8_t> bgra(sw * sh * 4);
        std::vector<uint8_t> bgr(sw * sh * 3);
        std::vector<uint8_t> y_plane(sw * sh);
        std::vector<uint8_t> uv_plane(sw * (sh / 2));
        std::vector<uint8_t> u_plane((sw / 2) * (sh / 2));
        std::vector<uint8_t> v_plane((sw / 2) * (sh / 2));

        for (uint32_t y = 0; y < sh; ++y) {
            for (uint32_t x = 0; x < sw; ++x) {
                uint8_t r = 0, g = 0, b = 0;
                if (y < sh / 2 && x < sw / 2) {
                    r = 255;
                } else if (y < sh / 2) {
                    g = 255;
                } else if (x < sw / 2) {
                    b = 255;
                } else {
                    r = 255;
                    g = 255;
                    b = 255;
                }
                bgra[(y * sw + x) * 4 + 0] = b;
                bgra[(y * sw + x) * 4 + 1] = g;
                bgra[(y * sw + x) * 4 + 2] = r;
                bgra[(y * sw + x) * 4 + 3] = 255;
                bgr[(y * sw + x) * 3 + 0] = b;
                bgr[(y * sw + x) * 3 + 1] = g;
                bgr[(y * sw + x) * 3 + 2] = r;
                y_plane[y * sw + x] = ref_y(r, g, b);
                if ((y & 1u) == 0 && (x & 1u) == 0) {
                    const uint32_t cy = y / 2;
                    const uint32_t cx = x / 2;
                    uv_plane[cy * sw + cx * 2 + 0] = ref_u(r, g, b);
                    uv_plane[cy * sw + cx * 2 + 1] = ref_v(r, g, b);
                    u_plane[cy * (sw / 2) + cx] = ref_u(r, g, b);
                    v_plane[cy * (sw / 2) + cx] = ref_v(r, g, b);
                }
            }
        }

        std::vector<uint8_t> yuyv(sw * sh * 2);
        DCAPTURE_CHECK(convert_to_yuyv422(
            bgra.data(), sw * 4, sw, sh, VirtualCameraPixelFormat::Bgra32, yuyv.data(), sw * 2, sw, sh));

        // Downscale 8x4 -> 4x2 and upscale 8x4 -> 12x6 for all 5 formats
        const std::pair<uint32_t, uint32_t> targets[] = {{4, 2}, {12, 6}};
        for (const auto& [dw, dh] : targets) {
            std::vector<uint8_t> out_bgra_yuyv(dw * dh * 2);
            std::vector<uint8_t> out_bgr_yuyv(dw * dh * 2);
            std::vector<uint8_t> out_yuyv_yuyv(dw * dh * 2);
            std::vector<uint8_t> out_nv12_yuyv(dw * dh * 2);
            std::vector<uint8_t> out_i420_yuyv(dw * dh * 2);

            DCAPTURE_CHECK(convert_to_yuyv422(
                bgra.data(), sw * 4, sw, sh, VirtualCameraPixelFormat::Bgra32, out_bgra_yuyv.data(), dw * 2, dw, dh));
            DCAPTURE_CHECK(convert_to_yuyv422(
                bgr.data(), sw * 3, sw, sh, VirtualCameraPixelFormat::Bgr24, out_bgr_yuyv.data(), dw * 2, dw, dh));
            DCAPTURE_CHECK(convert_to_yuyv422(
                yuyv.data(), sw * 2, sw, sh, VirtualCameraPixelFormat::Yuyv422, out_yuyv_yuyv.data(), dw * 2, dw, dh));
            DCAPTURE_CHECK(convert_nv12_to_yuyv422(
                y_plane.data(), sw, uv_plane.data(), sw, sw, sh, out_nv12_yuyv.data(), dw * 2, dw, dh));
            DCAPTURE_CHECK(convert_i420_to_yuyv422(
                y_plane.data(), sw, u_plane.data(), sw / 2, v_plane.data(), sw / 2, sw, sh, out_i420_yuyv.data(), dw * 2, dw, dh));

            DCAPTURE_CHECK(out_bgra_yuyv == out_bgr_yuyv);
            DCAPTURE_CHECK(out_bgra_yuyv == out_yuyv_yuyv);
            DCAPTURE_CHECK(out_bgra_yuyv == out_nv12_yuyv);
            DCAPTURE_CHECK(out_bgra_yuyv == out_i420_yuyv);

            // Check four corners in resized YUYV: TL=Red, TR=Green, BL=Blue, BR=White
            DCAPTURE_CHECK(out_bgra_yuyv[0] == ref_y(255, 0, 0));
            DCAPTURE_CHECK(out_bgra_yuyv[(dw - 2) * 2] == ref_y(0, 255, 0));
            DCAPTURE_CHECK(out_bgra_yuyv[(dh - 1) * dw * 2] == ref_y(0, 0, 255));
            DCAPTURE_CHECK(out_bgra_yuyv[(dh - 1) * dw * 2 + (dw - 2) * 2] == 235);

            // Also verify resized bottom-up BGR24 and top-down BGRA32 from all 5 formats
            std::vector<uint8_t> out_bgr24(dw * dh * 3);
            DCAPTURE_CHECK(convert_to_bgr24_bottom_up(
                bgra.data(), sw * 4, sw, sh, VirtualCameraPixelFormat::Bgra32, out_bgr24.data(), dw * 3, dw, dh));
            // Bottom-up row 0 = bottom of image: left=Blue, right=White
            DCAPTURE_CHECK(out_bgr24[0] == 255 && out_bgr24[1] == 0 && out_bgr24[2] == 0);
            DCAPTURE_CHECK(out_bgr24[(dw - 1) * 3 + 0] == 255 && out_bgr24[(dw - 1) * 3 + 1] == 255
                           && out_bgr24[(dw - 1) * 3 + 2] == 255);
            // Bottom-up last row = top of image: left=Red, right=Green
            const size_t top_off = static_cast<size_t>(dh - 1) * dw * 3;
            DCAPTURE_CHECK(out_bgr24[top_off + 0] == 0 && out_bgr24[top_off + 1] == 0 && out_bgr24[top_off + 2] == 255);
            DCAPTURE_CHECK(out_bgr24[top_off + (dw - 1) * 3 + 0] == 0 && out_bgr24[top_off + (dw - 1) * 3 + 1] == 255
                           && out_bgr24[top_off + (dw - 1) * 3 + 2] == 0);

            std::vector<uint8_t> out_bgra32(dw * dh * 4);
            DCAPTURE_CHECK(convert_i420_to_bgra32(
                y_plane.data(), sw, u_plane.data(), sw / 2, v_plane.data(), sw / 2, sw, sh, out_bgra32.data(), dw * 4, dw, dh));
            // Top-left = Red, bottom-right = White
            expect_near(out_bgra32[0], 0, 2);
            expect_near(out_bgra32[1], 0, 2);
            expect_near(out_bgra32[2], 255, 2);
            DCAPTURE_CHECK(out_bgra32[3] == 255);
            const size_t br_off = (static_cast<size_t>(dh - 1) * dw + (dw - 1)) * 4;
            expect_near(out_bgra32[br_off + 0], 255, 2);
            expect_near(out_bgra32[br_off + 1], 255, 2);
            expect_near(out_bgra32[br_off + 2], 255, 2);
            DCAPTURE_CHECK(out_bgra32[br_off + 3] == 255);
        }
    }

    void test_conversion_validation() {
        uint8_t buf[64] = {};
        // Null pointers
        DCAPTURE_CHECK(!convert_to_yuyv422(nullptr, 16, 4, 2, VirtualCameraPixelFormat::Bgra32, buf, 8, 4, 2));
        DCAPTURE_CHECK(!convert_to_yuyv422(buf, 16, 4, 2, VirtualCameraPixelFormat::Bgra32, nullptr, 8, 4, 2));
        // Zero or oversized dimensions
        DCAPTURE_CHECK(!convert_to_yuyv422(buf, 16, 0, 2, VirtualCameraPixelFormat::Bgra32, buf, 8, 4, 2));
        DCAPTURE_CHECK(!convert_to_yuyv422(buf, 16, 4, 2, VirtualCameraPixelFormat::Bgra32, buf, 8, 20000, 2));
        // Odd destination width for YUYV
        DCAPTURE_CHECK(!convert_to_yuyv422(buf, 16, 4, 2, VirtualCameraPixelFormat::Bgra32, buf, 10, 3, 2));
        // Insufficient stride
        DCAPTURE_CHECK(!convert_to_yuyv422(buf, 12, 4, 2, VirtualCameraPixelFormat::Bgra32, buf, 8, 4, 2));
        DCAPTURE_CHECK(!convert_to_bgr24_bottom_up(buf, 16, 4, 2, VirtualCameraPixelFormat::Bgra32, buf, 8, 4, 2));
        DCAPTURE_CHECK(!convert_to_bgra32(buf, 16, 4, 2, VirtualCameraPixelFormat::Bgra32, buf, 12, 4, 2));
        // Invalid enum value
        DCAPTURE_CHECK(!convert_to_yuyv422(buf, 16, 4, 2, static_cast<VirtualCameraPixelFormat>(99), buf, 8, 4, 2));
        // Planar null checks
        DCAPTURE_CHECK(!convert_nv12_to_yuyv422(buf, 4, nullptr, 4, 4, 2, buf, 8, 4, 2));
        DCAPTURE_CHECK(!convert_i420_to_yuyv422(buf, 4, buf, 2, nullptr, 2, 4, 2, buf, 8, 4, 2));
        // Single-pointer packed NV12 / I420 insufficient stride rejection
        DCAPTURE_CHECK(!convert_to_yuyv422(buf, 2, 4, 2, VirtualCameraPixelFormat::Nv12, buf, 8, 4, 2));
        DCAPTURE_CHECK(!convert_to_yuyv422(buf, 2, 4, 2, VirtualCameraPixelFormat::I420, buf, 8, 4, 2));
        DCAPTURE_CHECK(!convert_to_bgr24_bottom_up(buf, 2, 4, 2, VirtualCameraPixelFormat::Nv12, buf, 12, 4, 2));
        DCAPTURE_CHECK(!convert_to_bgr24_bottom_up(buf, 2, 4, 2, VirtualCameraPixelFormat::I420, buf, 12, 4, 2));
        DCAPTURE_CHECK(!convert_to_bgra32(buf, 2, 4, 2, VirtualCameraPixelFormat::Nv12, buf, 16, 4, 2));
        DCAPTURE_CHECK(!convert_to_bgra32(buf, 2, 4, 2, VirtualCameraPixelFormat::I420, buf, 16, 4, 2));
    }

    void test_sink_discovery_and_error_handling() {
        const auto devices = VirtualCameraSink::enumerate_devices();
        const bool installed = VirtualCameraSink::is_system_driver_installed();
        const std::string hint = VirtualCameraSink::setup_hint();
        DCAPTURE_CHECK(!hint.empty());
        (void) devices;
        (void) installed;

        VirtualCameraConfig default_cfg{};
        DCAPTURE_CHECK(!default_cfg.keep_aspect);
        DCAPTURE_CHECK(default_cfg.enable_syphon);
        DCAPTURE_CHECK(default_cfg.syphon_name.empty());

        VirtualCameraSink sink;
        DCAPTURE_CHECK(!sink.is_open());
        DCAPTURE_CHECK(sink.frames_submitted() == 0);
        DCAPTURE_CHECK(sink.frames_delivered() == 0);
        DCAPTURE_CHECK(!sink.is_syphon_active());
        DCAPTURE_CHECK(sink.syphon_frames_published() == 0);
        DCAPTURE_CHECK(sink.active_device_label().empty());
        DCAPTURE_CHECK(sink.last_error().empty());

        // Submitting while closed must safely return false
        std::vector<uint8_t> frame_data(16 * 8 * 4, 0);
        DCAPTURE_CHECK(!sink.submit_frame(frame_data.data(), 16 * 4, 16, 8, VirtualCameraPixelFormat::Bgra32, 1234));
        DCAPTURE_CHECK(!sink.submit_nv12(frame_data.data(), 16, frame_data.data(), 16, 16, 8, 1234));
        DCAPTURE_CHECK(!sink.submit_i420(frame_data.data(), 16, frame_data.data(), 8, frame_data.data(), 8, 16, 8, 1234));

        CapturedFrame cpu_frame{};
        cpu_frame.surface = CpuBgraSurface{frame_data.data(), 16 * 4, 16, 8};
        DCAPTURE_CHECK(!sink.submit_frame(cpu_frame));

        CapturedFrame gpu_frame{};
        gpu_frame.surface = DmaBufSurface{};
        DCAPTURE_CHECK(!sink.submit_frame(gpu_frame));

        // Invalid dimensions must fail cleanly with error string
        VirtualCameraConfig bad_cfg{};
        bad_cfg.width = 0;
        bad_cfg.height = 0;
        std::string err;
        DCAPTURE_CHECK(!sink.open(bad_cfg, &err));
        DCAPTURE_CHECK(!err.empty());
        DCAPTURE_CHECK(sink.last_error() == err);
        DCAPTURE_CHECK(sink.frames_delivered() == 0);
        DCAPTURE_CHECK(!sink.is_open());

        // Invalid fps must fail cleanly
        VirtualCameraConfig bad_fps{};
        bad_fps.fps_num = 0;
        err.clear();
        DCAPTURE_CHECK(!sink.open(bad_fps, &err));
        DCAPTURE_CHECK(!err.empty());
        DCAPTURE_CHECK(sink.last_error() == err);
        DCAPTURE_CHECK(!sink.is_open());

        // Nonexistent device path on Linux must fail safely without crashing
#if defined(__linux__) && !defined(__ANDROID__)
        VirtualCameraConfig missing_dev{};
        missing_dev.device_id = "/dev/video_dcapture_nonexistent_999";
        missing_dev.width = 320;
        missing_dev.height = 240;
        err.clear();
        DCAPTURE_CHECK(!sink.open(missing_dev, &err));
        DCAPTURE_CHECK(!err.empty());
        DCAPTURE_CHECK(!sink.is_open());

        // Odd width must be rejected for YUYV422 output on Linux
        VirtualCameraConfig odd_w{};
        odd_w.device_id = "/dev/video_dcapture_nonexistent_999";
        odd_w.width = 321;
        odd_w.height = 240;
        err.clear();
        DCAPTURE_CHECK(!sink.open(odd_w, &err));
        DCAPTURE_CHECK(!err.empty());
#endif

        // Move semantics must leave moved-from sink safely closed
        VirtualCameraSink moved_sink(std::move(sink));
        DCAPTURE_CHECK(!sink.is_open());
        DCAPTURE_CHECK(sink.frames_submitted() == 0);
        DCAPTURE_CHECK(sink.frames_delivered() == 0);
        DCAPTURE_CHECK(!sink.is_syphon_active());
        DCAPTURE_CHECK(sink.syphon_frames_published() == 0);
        DCAPTURE_CHECK(sink.active_device_label().empty());
        DCAPTURE_CHECK(sink.last_error().empty());
        sink.close();
        DCAPTURE_CHECK(!moved_sink.is_open());
        DCAPTURE_CHECK(!moved_sink.is_syphon_active());
        DCAPTURE_CHECK(moved_sink.syphon_frames_published() == 0);
        moved_sink.close();
    }

    void test_aspect_fit_geometry() {
        using dcapture::detail::AspectFitRect;
        using dcapture::detail::compute_aspect_fit_rect;

        // keep_aspect=false always returns the full destination rectangle.
        {
            const AspectFitRect r = compute_aspect_fit_rect(160, 90, 80, 60, false, true);
            DCAPTURE_CHECK(r.x == 0 && r.y == 0 && r.width == 80 && r.height == 60);
            DCAPTURE_CHECK(r.is_full(80, 60));
        }

        // Aspect difference <= 3% uses the full destination rectangle (no sliver bars).
        {
            const AspectFitRect exact = compute_aspect_fit_rect(1280, 720, 1920, 1080, true, true);
            DCAPTURE_CHECK(exact.is_full(1920, 1080));
            const AspectFitRect near_match = compute_aspect_fit_rect(1366, 768, 1920, 1080, true, true);
            DCAPTURE_CHECK(near_match.is_full(1920, 1080));
            const AspectFitRect two_pct = compute_aspect_fit_rect(102, 100, 100, 100, true, false);
            DCAPTURE_CHECK(two_pct.is_full(100, 100));
        }

        // 16:9 -> 4:3 letterbox: 80x45 centered vertically inside 80x60 (oy=7, top=7, bottom=8).
        {
            const AspectFitRect r = compute_aspect_fit_rect(160, 90, 80, 60, true, true);
            DCAPTURE_CHECK(r.x == 0 && r.y == 7 && r.width == 80 && r.height == 45);
        }

        // 4:3 -> 16:9 pillarbox: 120x90 centered horizontally inside 160x90 (ox=20).
        {
            const AspectFitRect r = compute_aspect_fit_rect(80, 60, 160, 90, true, true);
            DCAPTURE_CHECK(r.x == 20 && r.y == 0 && r.width == 120 && r.height == 90);
        }

        // YUYV422 alignment: odd pillarbox offset/width must stay even and strictly in-bounds.
        {
            const AspectFitRect r = compute_aspect_fit_rect(62, 100, 16, 16, true, true);
            DCAPTURE_CHECK((r.x & 1u) == 0);
            DCAPTURE_CHECK((r.width & 1u) == 0);
            DCAPTURE_CHECK(r.width >= 2 && r.x + r.width <= 16);
            DCAPTURE_CHECK(r.y == 0 && r.height == 16);
        }
    }

    void test_keep_aspect_letterbox_and_pillarbox() {
        using namespace dcapture::detail;

        // ---------------------------------------------------------------------
        // Case 1: 16:9 (160x90) -> 4:3 (80x60) letterbox (oy=7, fit_h=45).
        // Rows [0..43] = Red, rows [44..89] = Blue (even boundary for 4:2:0).
        // ---------------------------------------------------------------------
        {
            constexpr uint32_t sw = 160, sh = 90;
            constexpr uint32_t dw = 80, dh = 60;
            std::vector<uint8_t> src_bgra(sw * sh * 4);
            std::vector<uint8_t> src_y(sw * sh);
            std::vector<uint8_t> src_uv(sw * (sh / 2));
            std::vector<uint8_t> src_u((sw / 2) * (sh / 2));
            std::vector<uint8_t> src_v((sw / 2) * (sh / 2));

            for (uint32_t y = 0; y < sh; ++y) {
                const bool top = (y < 44);
                const uint8_t r = top ? 255 : 0;
                const uint8_t g = 0;
                const uint8_t b = top ? 0 : 255;
                for (uint32_t x = 0; x < sw; ++x) {
                    uint8_t* p = src_bgra.data() + (y * sw + x) * 4;
                    p[0] = b;
                    p[1] = g;
                    p[2] = r;
                    p[3] = 255;
                    src_y[y * sw + x] = ref_y(r, g, b);
                    if ((y & 1u) == 0 && (x & 1u) == 0) {
                        const uint32_t cy = y / 2;
                        const uint32_t cx = x / 2;
                        src_uv[cy * sw + cx * 2 + 0] = ref_u(r, g, b);
                        src_uv[cy * sw + cx * 2 + 1] = ref_v(r, g, b);
                        src_u[cy * (sw / 2) + cx] = ref_u(r, g, b);
                        src_v[cy * (sw / 2) + cx] = ref_v(r, g, b);
                    }
                }
            }

            // YUYV422 with padded stride
            constexpr uint32_t yuyv_stride = dw * 2 + 8;
            std::vector<uint8_t> yuyv(yuyv_stride * dh, 0xAA);
            DCAPTURE_CHECK(convert_to_yuyv422_ex(
                src_bgra.data(), sw * 4, sw, sh, VirtualCameraPixelFormat::Bgra32, yuyv.data(), yuyv_stride, dw, dh, true));
            for (uint32_t y = 0; y < dh; ++y) {
                const uint8_t* row = yuyv.data() + y * yuyv_stride;
                // Guard bytes beyond active row width remain untouched
                for (uint32_t pad = dw * 2; pad < yuyv_stride; ++pad)
                    DCAPTURE_CHECK(row[pad] == 0xAA);
                if (y < 7 || y >= 52) {
                    // Black bar: Y=16, U=128, V=128
                    for (uint32_t x = 0; x < dw; x += 2) {
                        DCAPTURE_CHECK(row[x * 2 + 0] == 16);
                        DCAPTURE_CHECK(row[x * 2 + 1] == 128);
                        DCAPTURE_CHECK(row[x * 2 + 2] == 16);
                        DCAPTURE_CHECK(row[x * 2 + 3] == 128);
                    }
                } else if (y < 29) {
                    // Upper centered band (dy 0..21 -> sy 1..43) = Red
                    DCAPTURE_CHECK(row[0] == ref_y(255, 0, 0));
                    DCAPTURE_CHECK(row[1] == ref_u(255, 0, 0));
                    DCAPTURE_CHECK(row[3] == ref_v(255, 0, 0));
                } else {
                    // Lower centered band (dy 22..44 -> sy 45..89) = Blue
                    DCAPTURE_CHECK(row[0] == ref_y(0, 0, 255));
                    DCAPTURE_CHECK(row[1] == ref_u(0, 0, 255));
                    DCAPTURE_CHECK(row[3] == ref_v(0, 0, 255));
                }
            }

            // NV12 and I420 -> YUYV422 with keep_aspect=true match BGRA32 letterbox
            std::vector<uint8_t> yuyv_nv12(yuyv_stride * dh, 0xAA);
            std::vector<uint8_t> yuyv_i420(yuyv_stride * dh, 0xAA);
            DCAPTURE_CHECK(convert_nv12_to_yuyv422_ex(
                src_y.data(), sw, src_uv.data(), sw, sw, sh, yuyv_nv12.data(), yuyv_stride, dw, dh, true));
            DCAPTURE_CHECK(convert_i420_to_yuyv422_ex(
                src_y.data(), sw, src_u.data(), sw / 2, src_v.data(), sw / 2, sw, sh, yuyv_i420.data(), yuyv_stride, dw, dh, true));
            DCAPTURE_CHECK(yuyv_nv12 == yuyv);
            DCAPTURE_CHECK(yuyv_i420 == yuyv);

            // BGR24 bottom-up with padded stride (top-down row y -> memory row dh - 1 - y)
            constexpr uint32_t bgr_stride = dw * 3 + 4;
            std::vector<uint8_t> bgr(bgr_stride * dh, 0xAA);
            DCAPTURE_CHECK(convert_to_bgr24_bottom_up_ex(
                src_bgra.data(), sw * 4, sw, sh, VirtualCameraPixelFormat::Bgra32, bgr.data(), bgr_stride, dw, dh, true));
            for (uint32_t top_y = 0; top_y < dh; ++top_y) {
                const uint32_t mem_y = dh - 1 - top_y;
                const uint8_t* row = bgr.data() + mem_y * bgr_stride;
                for (uint32_t pad = dw * 3; pad < bgr_stride; ++pad)
                    DCAPTURE_CHECK(row[pad] == 0xAA);
                if (top_y < 7 || top_y >= 52) {
                    for (uint32_t x = 0; x < dw; ++x) {
                        DCAPTURE_CHECK(row[x * 3 + 0] == 0 && row[x * 3 + 1] == 0 && row[x * 3 + 2] == 0);
                    }
                } else if (top_y < 29) {
                    // Upper centered band = Red (B=0, G=0, R=255)
                    DCAPTURE_CHECK(row[0] == 0 && row[1] == 0 && row[2] == 255);
                } else {
                    // Lower centered band = Blue (B=255, G=0, R=0)
                    DCAPTURE_CHECK(row[0] == 255 && row[1] == 0 && row[2] == 0);
                }
            }

            // BGRA32 top-down with padded stride
            constexpr uint32_t bgra_stride = dw * 4 + 8;
            std::vector<uint8_t> bgra(bgra_stride * dh, 0xAA);
            DCAPTURE_CHECK(convert_to_bgra32_ex(
                src_bgra.data(), sw * 4, sw, sh, VirtualCameraPixelFormat::Bgra32, bgra.data(), bgra_stride, dw, dh, true));
            for (uint32_t y = 0; y < dh; ++y) {
                const uint8_t* row = bgra.data() + y * bgra_stride;
                for (uint32_t pad = dw * 4; pad < bgra_stride; ++pad)
                    DCAPTURE_CHECK(row[pad] == 0xAA);
                if (y < 7 || y >= 52) {
                    for (uint32_t x = 0; x < dw; ++x) {
                        DCAPTURE_CHECK(row[x * 4 + 0] == 0 && row[x * 4 + 1] == 0 && row[x * 4 + 2] == 0
                                       && row[x * 4 + 3] == 255);
                    }
                } else if (y < 29) {
                    DCAPTURE_CHECK(row[0] == 0 && row[1] == 0 && row[2] == 255 && row[3] == 255);
                } else {
                    DCAPTURE_CHECK(row[0] == 255 && row[1] == 0 && row[2] == 0 && row[3] == 255);
                }
            }

            // keep_aspect=false must match stretch-to-fill conversion identically (no black bars).
            std::vector<uint8_t> yuyv_stretch(dw * 2 * dh, 0);
            std::vector<uint8_t> yuyv_direct(dw * 2 * dh, 0);
            DCAPTURE_CHECK(convert_to_yuyv422_ex(
                src_bgra.data(), sw * 4, sw, sh, VirtualCameraPixelFormat::Bgra32, yuyv_stretch.data(), dw * 2, dw, dh, false));
            DCAPTURE_CHECK(convert_to_yuyv422(
                src_bgra.data(), sw * 4, sw, sh, VirtualCameraPixelFormat::Bgra32, yuyv_direct.data(), dw * 2, dw, dh));
            DCAPTURE_CHECK(yuyv_stretch == yuyv_direct);
            // Row 0 is Red (not black!)
            DCAPTURE_CHECK(yuyv_stretch[0] == ref_y(255, 0, 0));
        }

        // ---------------------------------------------------------------------
        // Case 2: 4:3 (80x60) -> 16:9 (160x90) pillarbox (ox=20, fit_w=120).
        // Left half of source = Red, right half of source = Green.
        // ---------------------------------------------------------------------
        {
            constexpr uint32_t sw = 80, sh = 60;
            constexpr uint32_t dw = 160, dh = 90;
            std::vector<uint8_t> src_bgra(sw * sh * 4);
            for (uint32_t y = 0; y < sh; ++y) {
                for (uint32_t x = 0; x < sw; ++x) {
                    const bool left = (x < sw / 2);
                    uint8_t* p = src_bgra.data() + (y * sw + x) * 4;
                    p[0] = 0;
                    p[1] = left ? 0 : 255;
                    p[2] = left ? 255 : 0;
                    p[3] = 255;
                }
            }

            // YUYV422 pillarbox
            std::vector<uint8_t> yuyv(dw * 2 * dh, 0xCC);
            DCAPTURE_CHECK(convert_to_yuyv422_ex(
                src_bgra.data(), sw * 4, sw, sh, VirtualCameraPixelFormat::Bgra32, yuyv.data(), dw * 2, dw, dh, true));
            for (uint32_t y = 0; y < dh; ++y) {
                const uint8_t* row = yuyv.data() + y * dw * 2;
                for (uint32_t x = 0; x < 20; x += 2) {
                    DCAPTURE_CHECK(row[x * 2 + 0] == 16 && row[x * 2 + 1] == 128 && row[x * 2 + 2] == 16 && row[x * 2 + 3] == 128);
                }
                for (uint32_t x = 140; x < dw; x += 2) {
                    DCAPTURE_CHECK(row[x * 2 + 0] == 16 && row[x * 2 + 1] == 128 && row[x * 2 + 2] == 16 && row[x * 2 + 3] == 128);
                }
                // Centered image: [20..78] = Red, [80..138] = Green
                DCAPTURE_CHECK(row[20 * 2 + 0] == ref_y(255, 0, 0));
                DCAPTURE_CHECK(row[78 * 2 + 0] == ref_y(255, 0, 0));
                DCAPTURE_CHECK(row[80 * 2 + 0] == ref_y(0, 255, 0));
                DCAPTURE_CHECK(row[138 * 2 + 0] == ref_y(0, 255, 0));
            }

            // BGR24 bottom-up pillarbox
            std::vector<uint8_t> bgr(dw * 3 * dh, 0xCC);
            DCAPTURE_CHECK(convert_to_bgr24_bottom_up_ex(
                src_bgra.data(), sw * 4, sw, sh, VirtualCameraPixelFormat::Bgra32, bgr.data(), dw * 3, dw, dh, true));
            for (uint32_t y = 0; y < dh; ++y) {
                const uint8_t* row = bgr.data() + y * dw * 3;
                for (uint32_t x = 0; x < 20; ++x)
                    DCAPTURE_CHECK(row[x * 3 + 0] == 0 && row[x * 3 + 1] == 0 && row[x * 3 + 2] == 0);
                for (uint32_t x = 140; x < dw; ++x)
                    DCAPTURE_CHECK(row[x * 3 + 0] == 0 && row[x * 3 + 1] == 0 && row[x * 3 + 2] == 0);
                DCAPTURE_CHECK(row[20 * 3 + 0] == 0 && row[20 * 3 + 1] == 0 && row[20 * 3 + 2] == 255);
                DCAPTURE_CHECK(row[139 * 3 + 0] == 0 && row[139 * 3 + 1] == 255 && row[139 * 3 + 2] == 0);
            }

            // BGRA32 pillarbox
            std::vector<uint8_t> bgra(dw * 4 * dh, 0xCC);
            DCAPTURE_CHECK(convert_to_bgra32_ex(
                src_bgra.data(), sw * 4, sw, sh, VirtualCameraPixelFormat::Bgra32, bgra.data(), dw * 4, dw, dh, true));
            for (uint32_t y = 0; y < dh; ++y) {
                const uint8_t* row = bgra.data() + y * dw * 4;
                for (uint32_t x = 0; x < 20; ++x)
                    DCAPTURE_CHECK(row[x * 4 + 0] == 0 && row[x * 4 + 1] == 0 && row[x * 4 + 2] == 0 && row[x * 4 + 3] == 255);
                for (uint32_t x = 140; x < dw; ++x)
                    DCAPTURE_CHECK(row[x * 4 + 0] == 0 && row[x * 4 + 1] == 0 && row[x * 4 + 2] == 0 && row[x * 4 + 3] == 255);
                DCAPTURE_CHECK(row[20 * 4 + 0] == 0 && row[20 * 4 + 1] == 0 && row[20 * 4 + 2] == 255 && row[20 * 4 + 3] == 255);
                DCAPTURE_CHECK(row[139 * 4 + 0] == 0 && row[139 * 4 + 1] == 255 && row[139 * 4 + 2] == 0 && row[139 * 4 + 3] == 255);
            }

            // Invalid source must fail cleanly without overwriting destination buffer
            std::vector<uint8_t> untouched(dw * 4 * dh, 0x5A);
            DCAPTURE_CHECK(!convert_to_bgra32_ex(
                nullptr, sw * 4, sw, sh, VirtualCameraPixelFormat::Bgra32, untouched.data(), dw * 4, dw, dh, true));
            DCAPTURE_CHECK(untouched[0] == 0x5A && untouched.back() == 0x5A);
        }
    }

} // namespace

int main() {
    test_shared_header_abi();
    test_bgra32_and_bgr24_conversions();
    test_yuyv_nv12_i420_conversions();
    test_resizing_all_formats();
    test_conversion_validation();
    test_sink_discovery_and_error_handling();
    test_aspect_fit_geometry();
    test_keep_aspect_letterbox_and_pillarbox();
    std::cout << "virtual_camera_test: all checks passed\n";
    return 0;
}

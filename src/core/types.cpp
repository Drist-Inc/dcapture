#include "dcapture/frame.hpp"
#include "dcapture/types.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <limits>
#include <variant>

namespace dcapture {
    namespace {

        constexpr int kLocalPreviewMaxWidth = 1280;
        constexpr int kLocalPreviewMaxHeight = 720;
        constexpr int kRemotePreviewMaxWidth = 960;
        constexpr int kRemotePreviewMaxHeight = 540;

        [[nodiscard]] constexpr char ascii_lower(char c) noexcept {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        }

        [[nodiscard]] bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
            if (a.size() != b.size())
                return false;
            for (size_t i = 0; i < a.size(); ++i) {
                if (ascii_lower(a[i]) != ascii_lower(b[i]))
                    return false;
            }
            return true;
        }

        [[nodiscard]] FrameSize surface_dimensions(int width, int height, const Rect& content) noexcept {
            if (width <= 0 || height <= 0)
                return {};
            if (!content.empty() && content.x >= 0 && content.y >= 0) {
                if (content.x < width && content.y < height) {
                    const int clamped_w = std::min(content.width, width - content.x);
                    const int clamped_h = std::min(content.height, height - content.y);
                    return {clamped_w, clamped_h};
                }
            }
            return {width, height};
        }

        void log_invalid_enum_noexcept(const char* fn, const char* type_name, int value) noexcept {
            char buffer[128];
            const int len = std::snprintf(buffer, sizeof(buffer), "%s: invalid %s value %d", fn, type_name, value);
            if (len <= 0)
                return;
            const auto count = std::min<size_t>(static_cast<size_t>(len), sizeof(buffer) - 1);
            try {
                log_message(LogLevel::Error, std::string_view(buffer, count));
            } catch (...) {
                // Never propagate exceptions out of noexcept API functions.
            }
        }

    } // namespace

    FrameSize fit_within(int width, int height, int max_width, int max_height) noexcept {
        if (width <= 0 || height <= 0 || max_width <= 0 || max_height <= 0)
            return {};

        const int bound_w = std::min(max_width, kMaxFrameDimension);
        const int bound_h = std::min(max_height, kMaxFrameDimension);
        if (width <= bound_w && height <= bound_h)
            return {width, height};

        const int64_t w64 = static_cast<int64_t>(width);
        const int64_t h64 = static_cast<int64_t>(height);
        const int64_t bw64 = static_cast<int64_t>(bound_w);
        const int64_t bh64 = static_cast<int64_t>(bound_h);

        // Compare bound_w / width <= bound_h / height via exact 64-bit cross-multiplication.
        // For all int32_t inputs in [1, INT32_MAX], products stay <= (2^31 - 1)^2 < INT64_MAX.
        if (bw64 * h64 <= bh64 * w64) {
            const int64_t scaled_h = (h64 * bw64 + (w64 / 2)) / w64;
            return {bound_w, static_cast<int>(std::clamp<int64_t>(scaled_h, 1, bh64))};
        }

        const int64_t scaled_w = (w64 * bh64 + (h64 / 2)) / h64;
        return {static_cast<int>(std::clamp<int64_t>(scaled_w, 1, bw64)), bound_h};
    }

    FrameSize fit_nv12_within(int width, int height, int max_width, int max_height) noexcept {
        if (width <= 0 || height <= 0)
            return {};

        const bool native_bounds = (max_width == 0 && max_height == 0);
        const int eff_max_w = native_bounds ? kMaxFrameDimension : max_width;
        const int eff_max_h = native_bounds ? kMaxFrameDimension : max_height;
        if (eff_max_w < 2 || eff_max_h < 2)
            return {};

        const FrameSize fitted = fit_within(width, height, eff_max_w, eff_max_h);
        if (fitted.empty())
            return {};

        const int even_w = std::max(2, even_dimension_down(fitted.width));
        const int even_h = std::max(2, even_dimension_down(fitted.height));
        return {even_w, even_h};
    }

    std::optional<size_t> checked_bgra_bytes(int width, int height, int stride) noexcept {
        if (width <= 0 || height <= 0 || width > kMaxFrameDimension || height > kMaxFrameDimension)
            return std::nullopt;

        const int min_stride = width * 4; // width <= 16384 => min_stride <= 65536
        if (stride < min_stride)
            return std::nullopt;

        const auto u_stride = static_cast<size_t>(stride);
        const auto u_height = static_cast<size_t>(height);
        if (u_stride > std::numeric_limits<size_t>::max() / u_height)
            return std::nullopt;

        return u_stride * u_height;
    }

    std::string_view source_kind_name(SourceKind kind) noexcept {
        switch (kind) {
            case SourceKind::Screen:
                return "screen";
            case SourceKind::Window:
                return "window";
            case SourceKind::Portal:
                return "portal";
        }
        log_invalid_enum_noexcept("source_kind_name", "SourceKind", static_cast<int>(kind));
        return "unknown";
    }

    std::string_view windows_method_name(WindowsMethod method) noexcept {
        switch (method) {
            case WindowsMethod::Auto:
                return "auto";
            case WindowsMethod::Wgc:
                return "wgc";
            case WindowsMethod::Dxgi:
                return "dxgi";
            case WindowsMethod::Gdi:
                return "gdi";
        }
        log_invalid_enum_noexcept("windows_method_name", "WindowsMethod", static_cast<int>(method));
        return "unknown";
    }

    std::optional<WindowsMethod> parse_windows_method(std::string_view name) noexcept {
        if (ascii_iequals(name, "auto"))
            return WindowsMethod::Auto;
        if (ascii_iequals(name, "wgc"))
            return WindowsMethod::Wgc;
        if (ascii_iequals(name, "dxgi"))
            return WindowsMethod::Dxgi;
        if (ascii_iequals(name, "gdi"))
            return WindowsMethod::Gdi;
        return std::nullopt;
    }

    FrameSize CapturedFrame::dimensions() const noexcept {
        return std::visit(
            [](const auto& s) noexcept -> FrameSize {
                using T = std::decay_t<decltype(s)>;
                if constexpr (std::is_same_v<T, CpuBgraSurface>) {
                    if (s.width <= 0 || s.height <= 0)
                        return {};
                    return {s.width, s.height};
                } else {
                    return surface_dimensions(s.width, s.height, s.content);
                }
            },
            surface);
    }

    FrameSize preview_target_size(PreviewMode mode, int source_width, int source_height) noexcept {
        switch (mode) {
            case PreviewMode::Disabled:
                return {};
            case PreviewMode::Remote:
                return fit_within(source_width, source_height, kRemotePreviewMaxWidth, kRemotePreviewMaxHeight);
            case PreviewMode::Bounded:
                return fit_within(source_width, source_height, kLocalPreviewMaxWidth, kLocalPreviewMaxHeight);
            case PreviewMode::FullResolution:
                return fit_within(source_width, source_height, kMaxFrameDimension, kMaxFrameDimension);
        }
        log_invalid_enum_noexcept("preview_target_size", "PreviewMode", static_cast<int>(mode));
        return {};
    }

} // namespace dcapture

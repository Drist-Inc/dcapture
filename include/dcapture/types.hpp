#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace dcapture {

    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration = Clock::duration;

    constexpr int kMaxFrameDimension = 16384;
    constexpr int kMinCaptureFps = 1;
    constexpr int kMaxCaptureFps = 240;
    constexpr int kDefaultCaptureFps = 60;
    constexpr size_t kMaxSurfaceSlots = 16;

    constexpr std::chrono::milliseconds kDefaultStallAfter{1500};
    constexpr std::chrono::milliseconds kDefaultRetryEvery{1000};
    constexpr std::chrono::milliseconds kDefaultIdleRepeatEvery{1000};
    constexpr std::chrono::seconds kDefaultInitDeadline{5};

    struct Rect {
        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;

        [[nodiscard]] constexpr bool empty() const noexcept { return width <= 0 || height <= 0; }
        bool operator==(const Rect&) const = default;
    };

    struct FrameSize {
        int width = 0;
        int height = 0;

        [[nodiscard]] constexpr bool empty() const noexcept { return width <= 0 || height <= 0; }
        bool operator==(const FrameSize&) const = default;
    };

    [[nodiscard]] constexpr int clamp_fps(int fps) noexcept {
        return std::clamp(fps, kMinCaptureFps, kMaxCaptureFps);
    }

    [[nodiscard]] constexpr int even_dimension_down(int value) noexcept {
        if (value < 2)
            return 0;
        if (value > kMaxFrameDimension)
            return kMaxFrameDimension;
        return value & ~1;
    }

    [[nodiscard]] FrameSize fit_within(int width, int height, int max_width, int max_height) noexcept;
    [[nodiscard]] FrameSize fit_nv12_within(int width, int height, int max_width, int max_height) noexcept;
    [[nodiscard]] std::optional<size_t> checked_bgra_bytes(int width, int height, int stride) noexcept;

    enum class SourceKind : uint8_t
    {
        Screen,
        Window,
        Portal,
    };

    enum class WindowsMethod : uint8_t
    {
        Auto,
        Wgc,
        Dxgi,
        Gdi,
    };

    enum class ColorSpace : uint8_t
    {
        Srgb,
        Bt709Limited,
        Bt709Full,
        Bt601Limited,
        Bt2020Limited,
    };

    enum class LogLevel : uint8_t
    {
        Debug,
        Info,
        Warning,
        Error,
    };

    using LogCallback = std::function<void(LogLevel level, std::string_view message)>;

    void set_log_callback(LogCallback callback);
    void log_message(LogLevel level, std::string_view message);

    struct SourceInfo {
        int64_t id = 0;
        SourceKind kind = SourceKind::Screen;
        std::string title;
        uint32_t process_id = 0;
        int width = 0;
        int height = 0;
        bool primary = false;
    };

    struct DemandState {
        bool encode = true;
        bool local_preview = false;
        bool remote_preview = false;

        [[nodiscard]] constexpr bool any_active() const noexcept {
            return encode || local_preview || remote_preview;
        }
        bool operator==(const DemandState&) const = default;
    };

    struct WindowsOptions {
        WindowsMethod method = WindowsMethod::Auto;
        void* d3d11_device = nullptr;     // Optional caller ID3D11Device*
        uint64_t preferred_adapter_luid = 0;
        bool enable_hybrid_gpu = true;
        bool enable_subwindow_compose = true;
        bool capture_cursor = true;
        bool hide_border = true;
    };

    struct LinuxOptions {
        uint64_t target_drm_device_id = 0; // dev_t of target GPU render node for modifier negotiation
        std::string restore_token;         // Optional XDG Portal restore_token
        bool prefer_dmabuf = true;
        bool enable_explicit_sync = true;
        bool enable_early_release = true;
        bool allow_x11_fallback = true;
        bool embed_cursor = true;
    };

    struct MacosOptions {
        bool use_system_picker = false; // macOS 14+ SCContentSharingPicker
        bool capture_cursor = true;
        bool prefer_nv12_420v = true;
    };

    struct CaptureConfig {
        SourceKind kind = SourceKind::Screen;
        int64_t source_id = 0;
        int max_fps = kDefaultCaptureFps;
        FrameSize max_size{0, 0}; // 0,0 = native source resolution
        bool allow_gpu_output = true;
        DemandState initial_demand{};
        Duration stall_after = kDefaultStallAfter;
        Duration retry_every = kDefaultRetryEvery;
        Duration idle_repeat_every = kDefaultIdleRepeatEvery;
        WindowsOptions windows{};
        LinuxOptions linux_opts{};
        MacosOptions macos{};
    };

    struct FrameTiming {
        int64_t capture_ts_us = 0; // Compositor/source timestamp in microseconds (QPC/CLOCK_MONOTONIC)
        int64_t arrival_ts_us = 0; // Local monotonic receipt time in microseconds
        bool repeated = false;     // True if repeated from held frame during idle heartbeat
    };

    [[nodiscard]] std::string_view source_kind_name(SourceKind kind) noexcept;
    [[nodiscard]] std::string_view windows_method_name(WindowsMethod method) noexcept;
    [[nodiscard]] std::optional<WindowsMethod> parse_windows_method(std::string_view name) noexcept;

} // namespace dcapture

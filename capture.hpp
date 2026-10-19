#pragma once

#include "media/timing_stats.hpp"

#include "media/media_config.hpp"
#include "media/types.hpp"
#include <optional>
#include <string_view>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace driscord::media {

    struct CaptureMetrics {
        uint64_t received = 0;
        uint64_t upstream_skipped = 0;
        uint64_t rate_limited = 0;
        uint64_t converted = 0;
        uint64_t replaced = 0;
        uint64_t consumed = 0;
        uint64_t no_slot = 0;
        uint64_t received_span_us = 0;
        uint64_t conversion_us = 0;
        uint64_t conversion_max_us = 0;
        TimingStats intervals;
        TimingStats pts_intervals;
        TimingStats conversion;
        TimingStats age;
        TimingStats import_time;
        TimingStats render_submit_time;
        TimingStats cuda_map_time;
        TimingStats copy_submit_time;
        TimingStats sync_time;
        TimingStats release_time;
    };

    enum class DesktopCaptureKind
    {
        Screen,
        Window,
        Portal,
    };

    enum class WindowCaptureMethod
    {
        Wgc,
        Gdi,
    };

    inline constexpr WindowCaptureMethod kDefaultWindowCaptureMethod = WindowCaptureMethod::Wgc;

    std::string_view window_capture_method_name(WindowCaptureMethod method);

    std::optional<WindowCaptureMethod> parse_window_capture_method(std::string_view name);

    struct DesktopCaptureSource {
        int64_t id = 0;
        std::string title;
    };

    struct CaptureSelection {
        DesktopCaptureKind kind = DesktopCaptureKind::Screen;
        int64_t id = 0;
    };

    struct DesktopCaptureTarget {
        CaptureSelection selection;
        std::string title;
    };

    struct DesktopCaptureThumbnail {
        std::vector<uint8_t> rgba;
        int width = 0;
        int height = 0;
    };

    class WebRtcRuntime;

    namespace detail {
        class DesktopVideoSource;
    }

    struct ScreenCaptureCallbacks {
        std::function<void()> on_ended;
        std::function<void(bool paused)> on_paused;
        std::function<void(std::string message)> on_error;
        std::function<void(VideoFrameView frame)> on_preview;
    };

    class ScreenCapture final {
    public:
        ScreenCapture(WebRtcRuntime& runtime,
                      ScreenCaptureCallbacks callbacks,
                      int injected_max_fps = kDefaultScreenFps);
        ~ScreenCapture();

        ScreenCapture(const ScreenCapture&) = delete;
        ScreenCapture& operator=(const ScreenCapture&) = delete;

        [[nodiscard]] bool start(DesktopCaptureKind kind,
                                 int64_t source_id,
                                 int max_fps,
                                 int max_width,
                                 int max_height,
                                 WindowCaptureMethod window_method);
        void stop() noexcept;
        [[nodiscard]] bool failed() const noexcept;
        [[nodiscard]] bool paused() const noexcept;

        [[nodiscard]] bool
        submit_bgra_frame(std::span<const uint8_t> bgra, int width, int height, int stride, int64_t timestamp_us);
        void set_preview_enabled(bool enabled, bool full_resolution = false);
        void set_remote_preview_enabled(bool enabled);

        [[nodiscard]] static bool portal_available();
        [[nodiscard]] static std::vector<DesktopCaptureSource> sources(DesktopCaptureKind kind);
        [[nodiscard]] static std::optional<uint32_t> window_process(int64_t window_id);
        [[nodiscard]] static DesktopCaptureThumbnail
        thumbnail(DesktopCaptureKind kind, int64_t source_id, int max_width, int max_height);

    private:
        friend class LiveKitClient;

        [[nodiscard]] detail::DesktopVideoSource* shared_source() const noexcept;

        struct Impl;
        std::shared_ptr<Impl> impl_;
    };

} // namespace driscord::media

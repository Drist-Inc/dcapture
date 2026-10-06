#pragma once

#include "media/video/screen/session.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace driscord::media {

    class WebRtcRuntime;

    namespace detail {
        class DesktopVideoSource;
    }

    struct ScreenCaptureCallbacks {
        std::function<void()> on_ended;
        std::function<void(bool paused)> on_paused;
        std::function<void(std::string message)> on_error;
        std::function<void(DecodedVideoFrameView frame)> on_preview;
    };

    class ScreenCapture final {
    public:
        ScreenCapture(WebRtcRuntime& runtime, ScreenCaptureCallbacks callbacks);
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
        void set_preview_enabled(bool enabled);

        [[nodiscard]] static bool portal_available();
        [[nodiscard]] static std::vector<DesktopCaptureSource> sources(DesktopCaptureKind kind);
        [[nodiscard]] static DesktopCaptureThumbnail
        thumbnail(DesktopCaptureKind kind, int64_t source_id, int max_width, int max_height);

    private:
        friend class ScreenSession;

        [[nodiscard]] detail::DesktopVideoSource* shared_source() const noexcept;

        struct Impl;
        std::shared_ptr<Impl> impl_;
    };

} // namespace driscord::media

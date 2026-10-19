#include "media/video/screen/video_source.hpp"

namespace driscord::media::detail {

    bool DesktopVideoSource::portal_available() { return false; }

    std::vector<DesktopCaptureSource> DesktopVideoSource::sources(DesktopCaptureKind) { return {}; }

    std::optional<uint32_t> DesktopVideoSource::window_process(int64_t) { return std::nullopt; }

    DesktopCaptureThumbnail DesktopVideoSource::grab_thumbnail(DesktopCaptureKind, int64_t, int, int) { return {}; }

    bool DesktopVideoSource::start_capture(DesktopCaptureKind,
                                           int64_t,
                                           int max_fps,
                                           int max_width,
                                           int max_height,
                                           WindowCaptureMethod) {
        stop_capture();
        if (max_fps <= 0 || max_fps > kMaxScreenFps || max_width < 0 || max_height < 0 ||
            ((max_width == 0) != (max_height == 0)))
            return false;
        capture_state_ = CaptureState::Failed;
        report_error("Screen sharing is unavailable on this platform");
        return false;
    }

    void DesktopVideoSource::wait_until(std::chrono::steady_clock::time_point deadline) {
        std::this_thread::sleep_until(deadline);
    }

} // namespace driscord::media::detail

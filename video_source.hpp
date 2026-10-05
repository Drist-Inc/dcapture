#pragma once

#include "media/video/screen/capture_hold.hpp"
#include "media/video/screen/session.hpp"

#include "api/media_stream_interface.h"
#include "api/video/adapted_video_track_source.h"
#include "api/video/i420_buffer.h"
#include "common_video/include/video_frame_buffer_pool.h"
#include "modules/desktop_capture/desktop_capturer.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace driscord::media::detail {

class DesktopVideoSource
    : public webrtc::AdaptedVideoTrackSource,
      private webrtc::DesktopCapturer::Callback {
public:
    enum class CaptureState {
        Stopped,
        Running,
        Paused,
        Failed,
        FailedPaused,
        StoppedFailed,
    };

    using ErrorCallback = std::function<void(std::string)>;
    using EndedCallback = std::function<void()>;
    using PausedCallback = std::function<void(bool paused)>;

    DesktopVideoSource(ErrorCallback on_error,
        EndedCallback on_capture_ended,
        PausedCallback on_capture_paused = { });
    ~DesktopVideoSource() override;

    bool submit_bgra(std::span<const uint8_t> bgra,
        int width,
        int height,
        int stride,
        int64_t timestamp_us);

    [[nodiscard]] static bool portal_available();
    [[nodiscard]] static std::vector<DesktopCaptureSource> sources(
        DesktopCaptureKind kind);
    [[nodiscard]] static DesktopCaptureThumbnail grab_thumbnail(
        DesktopCaptureKind kind,
        int64_t source_id,
        int max_width,
        int max_height);
    bool start_capture(DesktopCaptureKind kind,
        int64_t source_id,
        int max_fps,
        int max_width,
        int max_height,
        WindowCaptureMethod window_method);
    void stop_capture() noexcept;
    [[nodiscard]] bool capture_failed() const noexcept;
    [[nodiscard]] bool capture_paused() const noexcept;

    webrtc::MediaSourceInterface::SourceState state() const override;
    bool remote() const override;
    bool is_screencast() const override;
    std::optional<bool> needs_denoising() const override;

private:
    enum class GdiFallback {
        Unavailable,
        Available,
        Requested,
    };

    struct Adaptation {
        int width = 0;
        int height = 0;
        int crop_width = 0;
        int crop_height = 0;
        int crop_x = 0;
        int crop_y = 0;
    };

    static std::unique_ptr<webrtc::DesktopCapturer> make_capturer(
        DesktopCaptureKind kind,
        WindowCaptureMethod window_method = WindowCaptureMethod::Gdi);
    void report_error(std::string message) const;
    void OnCaptureResult(webrtc::DesktopCapturer::Result result,
        std::unique_ptr<webrtc::DesktopFrame> frame) override;
    std::optional<Adaptation> adapt(int width, int height, int64_t timestamp_us);
    void emit(const webrtc::scoped_refptr<webrtc::I420Buffer>& input,
        const Adaptation& adaptation,
        int64_t timestamp_us);
    void repeat_held_frame(int64_t timestamp_us);
    [[nodiscard]] bool request_gdi_fallback();
    [[nodiscard]] bool take_gdi_fallback();

    const ErrorCallback on_error_;
    const EndedCallback on_capture_ended_;
    const PausedCallback on_capture_paused_;
    std::mutex capture_mutex_;
    std::thread capture_thread_;
    std::atomic<CaptureState> capture_state_ { CaptureState::Stopped };
    std::atomic<int> max_width_ { 0 };
    std::atomic<int> max_height_ { 0 };
    webrtc::VideoFrameBufferPool buffer_pool_;
    std::mutex held_mutex_;
    webrtc::scoped_refptr<webrtc::I420Buffer> held_frame_;
    CaptureHold hold_ { CaptureHold::Clock::now() };
    GdiFallback gdi_fallback_ = GdiFallback::Unavailable;
};

}

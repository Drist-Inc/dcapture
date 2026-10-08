#pragma once

#include "media/video/screen/capture.hpp"
#include "media/video/screen/capture_hold.hpp"

#include "api/media_stream_interface.h"
#include "api/video/i420_buffer.h"
#include "media/video/video_source.hpp"
#include "modules/desktop_capture/desktop_capturer.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace driscord::media::detail {

    struct D3dDevice;

    class DesktopVideoSource
        : public VideoSource
        , private webrtc::DesktopCapturer::Callback {
    public:
        enum class CaptureState
        {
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
        using GpuDeviceProvider = std::function<std::shared_ptr<D3dDevice>()>;

        DesktopVideoSource(ErrorCallback on_error,
                           EndedCallback on_capture_ended,
                           PausedCallback on_capture_paused = {},
                           GpuDeviceProvider gpu_device = {});
        ~DesktopVideoSource() override;

        void OnCaptureResult(webrtc::DesktopCapturer::Result result,
                             std::unique_ptr<webrtc::DesktopFrame> frame) override;
        bool submit_bgra(std::span<const uint8_t> bgra, int width, int height, int stride, int64_t timestamp_us);
        bool submit_native(const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame, int64_t timestamp_us);

        [[nodiscard]] static bool portal_available();
        [[nodiscard]] static std::vector<DesktopCaptureSource> sources(DesktopCaptureKind kind);
        [[nodiscard]] static DesktopCaptureThumbnail
        grab_thumbnail(DesktopCaptureKind kind, int64_t source_id, int max_width, int max_height);
        bool start_capture(DesktopCaptureKind kind,
                           int64_t source_id,
                           int max_fps,
                           int max_width,
                           int max_height,
                           WindowCaptureMethod window_method);
        void stop_capture() noexcept;
        [[nodiscard]] bool capture_failed() const noexcept;
        [[nodiscard]] bool capture_paused() const noexcept;

        bool is_screencast() const override;
        std::optional<bool> needs_denoising() const override;

    private:
        static std::unique_ptr<webrtc::DesktopCapturer>
        make_capturer(DesktopCaptureKind kind, WindowCaptureMethod window_method = WindowCaptureMethod::Gdi);
        void run_capture(DesktopCaptureKind kind,
                         webrtc::DesktopCapturer::SourceId source_id,
                         int max_fps,
                         WindowCaptureMethod window_method,
                         const std::function<void(bool)>& ready);
        static void wait_until(std::chrono::steady_clock::time_point deadline);
        bool capture_tick(const std::function<void()>& probe,
                          bool hidden,
                          int max_fps,
                          std::chrono::steady_clock::time_point& deadline);
        void report_error(std::string message) const;
        void repeat_held_frame(int64_t timestamp_us);
        bool matches_held_source(int width, int height);

        const ErrorCallback on_error_;
        const EndedCallback on_capture_ended_;
        const PausedCallback on_capture_paused_;
        const GpuDeviceProvider gpu_device_;
        std::mutex mutex_;
        std::thread capture_thread_;
        std::atomic<CaptureState> capture_state_{CaptureState::Stopped};
        std::pair<int, int> max_resolution_{0, 0};
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> held_frame_;
        std::pair<int, int> held_source_size_{0, 0};
        CaptureHold hold_{CaptureHold::Clock::now()};
    };

} // namespace driscord::media::detail

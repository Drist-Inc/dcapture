#pragma once

#include "media/video/gpu/frame_geometry.hpp"
#include "media/video/screen/capture.hpp"
#include "media/video/screen/capture_hold.hpp"

#include "api/media_stream_interface.h"
#include "api/video/i420_buffer.h"
#include "media/video/video_source.hpp"
#if !defined(__ANDROID__)
#include "modules/desktop_capture/desktop_capturer.h"
#endif

#include <array>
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

    struct HardwareDevice;

    class DesktopVideoSource
        : public VideoSource
#if !defined(__ANDROID__)
        , private webrtc::DesktopCapturer::Callback
#endif
    {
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

        enum class GpuDeviceRequest
        {
            Probe,
            Snapshot,
        };

        using ErrorCallback = std::function<void(std::string)>;
        using EndedCallback = std::function<void()>;
        using PausedCallback = std::function<void(bool paused)>;
        using GpuDeviceProvider = std::function<std::optional<HardwareDevice>(GpuDeviceRequest)>;
        using AdapterProvider = std::function<int64_t()>;
        using PreviewCallback = std::function<void(VideoFrameView frame)>;

        enum class Preview
        {
            Include,
            Skip,
        };

        DesktopVideoSource(ErrorCallback on_error,
                           EndedCallback on_capture_ended,
                           PausedCallback on_capture_paused = {},
                           PreviewCallback on_preview = {},
                           GpuDeviceProvider gpu_device = {},
                           AdapterProvider render_adapter = {},
                           int injected_max_fps = kDefaultScreenFps);
        ~DesktopVideoSource() override;

#if !defined(__ANDROID__)
        void OnCaptureResult(webrtc::DesktopCapturer::Result result,
                             std::unique_ptr<webrtc::DesktopFrame> frame) override;
#endif
        bool submit_native(const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame, int64_t timestamp_us);
        void repeat_idle_frame(int64_t timestamp_us,
                               const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& latest_native = {});
        bool submit_bgra(std::span<const uint8_t> bgra,
                         int width,
                         int height,
                         int stride,
                         int64_t timestamp_us,
                         Preview preview = Preview::Include);
        void set_preview_enabled(bool enabled, bool full_resolution = false);
        void set_remote_preview_enabled(bool enabled);

        [[nodiscard]] static bool portal_available();
        [[nodiscard]] static std::vector<DesktopCaptureSource> sources(DesktopCaptureKind kind);
        [[nodiscard]] static std::optional<uint32_t> window_process(int64_t window_id);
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
        [[nodiscard]] int max_fps() const noexcept;
        [[nodiscard]] std::optional<CaptureMetrics> capture_metrics(bool reset = false);

        bool is_screencast() const override;
        std::optional<bool> needs_denoising() const override;
        bool GetStats(Stats* stats) override;
        void RequestRefreshFrame() override;

    private:
        enum class LocalPreviewMode
        {
            Disabled,
            Bounded,
            FullResolution,
        };

#if !defined(__ANDROID__)
        static std::unique_ptr<webrtc::DesktopCapturer>
        make_capturer(DesktopCaptureKind kind,
                      WindowCaptureMethod window_method = WindowCaptureMethod::Gdi,
                      std::function<void(const webrtc::DesktopFrame&)> on_preview = {});
        void run_capture(DesktopCaptureKind kind,
                         webrtc::DesktopCapturer::SourceId source_id,
                         int max_fps,
                         WindowCaptureMethod window_method,
                         const std::function<void(bool)>& ready);
#endif
        static void wait_until(std::chrono::steady_clock::time_point deadline);
        bool capture_tick(const std::function<void()>& probe,
                          bool hidden,
                          int max_fps,
                          std::chrono::steady_clock::time_point& deadline,
                          const std::function<bool(std::chrono::steady_clock::time_point)>& wait_for_frame = {});
        void report_error(std::string message) const;
        bool repeat_held_frame(int64_t timestamp_us);
        bool publish_screen_frame(const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame,
                                  const Adaptation& adaptation,
                                  int64_t timestamp_us);
        bool matches_held_source(int width, int height);
        bool preview_due(int64_t timestamp_us);
        FrameSize preview_size(int width, int height) const;
        void update_preview_mode();
        void publish_preview(std::span<const uint8_t> bgra, int width, int height, int stride, int64_t timestamp_us);
        void publish_preview(VideoFrameView frame);

        using PreviewPixels = std::shared_ptr<std::vector<uint8_t>>;
        PreviewPixels acquire_preview_pixels(size_t size);

        const ErrorCallback on_error_;
        const EndedCallback on_capture_ended_;
        const PausedCallback on_capture_paused_;
        const GpuDeviceProvider gpu_device_;
        const AdapterProvider render_adapter_;
        const PreviewCallback on_preview_;
        std::atomic<PreviewMode> preview_mode_{PreviewMode::Disabled};
        std::atomic<uint64_t> preview_refresh_generation_{0};
        std::optional<int64_t> last_preview_timestamp_us_;
        std::optional<int64_t> preview_deadline_us_;
        int preview_deadline_fps_ = 0;
        std::mutex mutex_;
        std::function<std::optional<CaptureMetrics>(bool)> capture_metrics_;
        std::vector<uint8_t> scaled_bgra_;
        std::array<PreviewPixels, 3> preview_pool_;
        LocalPreviewMode local_preview_mode_ = LocalPreviewMode::Disabled;
        bool remote_preview_enabled_ = false;
        std::thread capture_thread_;
        std::atomic<CaptureState> capture_state_{CaptureState::Stopped};
        std::atomic<int> max_fps_;
        std::pair<int, int> input_size_{0, 0};
        std::pair<int, int> max_resolution_{0, 0};
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> held_frame_;
        std::pair<int, int> held_source_size_{0, 0};
        CaptureHold hold_{CaptureHold::Clock::now()};
        CaptureHeartbeat heartbeat_;
        std::atomic<bool> refresh_requested_{false};
    };

} // namespace driscord::media::detail

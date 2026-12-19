#pragma once

#include "media/video/gpu/frame_geometry.hpp"
#include "media/video/screen/capture.hpp"
#include "media/video/screen/capture_hold.hpp"
#include "media/video/screen/capture_routes.hpp"
#include "utils/metrics.hpp"

#include "api/media_stream_interface.h"
#include "api/video/i420_buffer.h"
#include "media/video/video_source.hpp"
#if !defined(__ANDROID__)
#include "modules/desktop_capture/desktop_capturer.h"
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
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
        using PreviewCallback = std::function<void(PreviewMode, VideoFrameView)>;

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
        void set_local_preview_fps(int fps);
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
        void set_diagnostic_context(std::string context);
        void set_diagnostic_dynacast(bool active);

        struct PreviewBufferMetrics {
            uint64_t allocations = 0;
            uint64_t temporary_allocations = 0;
            uint64_t no_free_slot = 0;
            size_t live_buffers = 0;
            size_t live_temporary_buffers = 0;
            size_t live_bytes = 0;
            size_t peak_buffers = 0;
            size_t peak_bytes = 0;
            size_t occupied_slots = 0;
        };
        [[nodiscard]] PreviewBufferMetrics preview_buffer_metrics();

        void begin_capture_metrics();
        [[nodiscard]] std::optional<CaptureMetrics> finish_capture_metrics();

        bool is_screencast() const override;
        std::optional<bool> needs_denoising() const override;
        bool GetStats(Stats* stats) override;
        void RequestRefreshFrame() override;

    private:
        enum class FrameOrigin
        {
            Fresh,
            Repeated
        };
        enum class CaptureDrop
        {
            Adaptation,
            NoBuffer,
            Conversion
        };
        bool submit_native_frame(const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame,
                                 int64_t timestamp_us,
                                 FrameOrigin origin);
        void record_capture_frame(FrameOrigin origin, int width, int height, bool gpu);
        void record_capture_drop(CaptureDrop reason);
        void log_capture_summary(bool final = false);

#if !defined(__ANDROID__)
        static std::unique_ptr<webrtc::DesktopCapturer>
        make_capturer(DesktopCaptureKind kind, WindowCaptureMethod window_method = WindowCaptureMethod::Gdi);
        void run_capture(DesktopCaptureKind kind,
                         webrtc::DesktopCapturer::SourceId source_id,
                         int max_fps,
                         WindowCaptureMethod window_method,
                         const std::function<void(bool)>& ready);
#endif
        void wait_until(utils::MetricsClock::time_point deadline);
        void wait_until_cv(utils::MetricsClock::time_point deadline);
        void wake_capture() noexcept;
        void set_wake_handler(std::function<void()> handler);
        [[nodiscard]] bool should_wake_capture() const noexcept;
        bool capture_tick(const std::function<void()>& probe,
                          bool hidden,
                          int max_fps,
                          utils::MetricsClock::time_point& deadline,
                          const std::function<bool(utils::MetricsClock::time_point)>& wait_for_frame = {});
        void report_error(std::string message) const;
        bool repeat_held_frame(int64_t timestamp_us);
        bool publish_screen_frame(const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame,
                                  const Adaptation& adaptation,
                                  int64_t timestamp_us);
        void repeat_thumbnail(int64_t timestamp_us);
        struct PreviewOutput {
            std::atomic<PreviewMode> mode{PreviewMode::Disabled};
            std::atomic<uint64_t> generation{0};
            uint64_t scheduled = 0;
            uint64_t delivered = 0;
            std::optional<int64_t> pending_us;
            std::optional<int64_t> last_timestamp_us;
            std::optional<int64_t> deadline_us;
            int deadline_fps = 0;
            void reset();
        };
        bool preview_due(PreviewMode mode, int64_t timestamp_us, bool fresh);
        static FrameSize preview_size(PreviewMode mode, int width, int height);
        static bool
        convert_nv12_to_bgra(webrtc::VideoFrameBuffer& frame, FrameSize size, std::span<uint8_t> dst, int dst_stride);
        void publish_preview(const BgraVideoFrameView& frame, bool fresh = true);
        void publish_preview(PreviewMode mode, VideoFrameView frame);

        using PreviewPixels = std::shared_ptr<std::vector<uint8_t>>;
        PreviewPixels acquire_preview_pixels(size_t size);
        struct PreviewAccounting;
        std::shared_ptr<PreviewAccounting> preview_accounting_;
        const uint64_t diagnostic_id_;
        std::string diagnostic_context_;
        std::optional<bool> diagnostic_dynacast_;
        struct CaptureDiagnostics {
            utils::MetricsClock::time_point started = utils::MetricsClock::now();
            utils::MetricsClock::time_point reported = started;
            std::optional<utils::MetricsClock::time_point> last_fresh;
            uint64_t fresh = 0;
            uint64_t repeated = 0;
            uint64_t forwarded = 0;
            uint64_t adaptation_drops = 0;
            uint64_t conversion_drops = 0;
            uint64_t no_buffer_drops = 0;
            uint64_t total_fresh = 0;
            uint64_t total_repeated = 0;
            uint64_t total_forwarded = 0;
            uint64_t total_adaptation_drops = 0;
            uint64_t total_conversion_drops = 0;
            uint64_t total_no_buffer_drops = 0;
            uint64_t gpu_pool_id = 0;
            std::pair<int, int> source_size{0, 0};
            std::pair<int, int> output_size{0, 0};
            bool gpu = false;
            bool active = false;
        } diagnostics_;
        std::function<std::optional<CaptureMetrics>()> capture_diagnostics_;
        std::optional<CaptureMetrics> previous_capture_diagnostics_;

        std::array<PreviewPixels, 3> preview_pool_;

        struct FrameState {
            std::pair<int, int> input_size{0, 0};
            std::pair<int, int> max_resolution{0, 0};
            webrtc::scoped_refptr<webrtc::VideoFrameBuffer> held_frame;
            std::pair<int, int> held_source_size{0, 0};
            bool held_frame_stale = false;
            CaptureHeartbeat heartbeat;
        };

        const ErrorCallback on_error_;
        const EndedCallback on_capture_ended_;
        const PausedCallback on_capture_paused_;
        const GpuDeviceProvider gpu_device_;
        const AdapterProvider render_adapter_;
        const PreviewCallback on_preview_;

        PreviewOutput local_preview_;
        PreviewOutput remote_preview_;
        std::optional<BgraVideoFrameView> latest_thumbnail_;
        std::atomic<int> local_preview_fps_{kDefaultLocalPreviewFps};
        DesktopCaptureKind capture_kind_ = DesktopCaptureKind::Screen;
        bool had_cursor_ = false;

        std::mutex mutex_;
        std::function<std::optional<CaptureMetrics>(bool)> capture_metrics_;
        FrameState frame_;

        std::vector<uint8_t> scaled_bgra_;
        CaptureHold hold_{CaptureHold::Clock::now()};

        std::thread capture_thread_;
        std::atomic<CaptureState> capture_state_{CaptureState::Stopped};
        std::atomic<int> max_fps_;
        std::atomic<bool> refresh_requested_{false};
        std::mutex wake_mutex_;
        std::condition_variable wake_cv_;
        std::atomic<uint64_t> wake_generation_{0};
        uint64_t observed_wake_generation_ = 0;
        std::function<void()> wake_handler_;
#if defined(_WIN32)
        void* platform_waiter_ = nullptr;
#endif
    };

} // namespace driscord::media::detail

#include "media/video/screen/video_source.hpp"

#include "media/video/codecs/hardware_encoding.hpp"
#include "media/video/gpu/frame_geometry.hpp"
#include "media/video/gpu/macos/cv_pixel_frame.hpp"
#include "media/video/screen/macos/sck_capture.hpp"

#include "libyuv/convert_argb.h"
#include "modules/desktop_capture/desktop_and_cursor_composer.h"
#include "modules/desktop_capture/desktop_capture_options.h"
#include "modules/desktop_capture/desktop_frame.h"
#include "rtc_base/time_utils.h"
#include "utils/log.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>

#include <array>

namespace driscord::media::detail {
    using Clock = utils::MetricsClock;

    namespace {
        void request_screen_capture_access() {
            static const bool allowed = [] {
                const bool granted = CGPreflightScreenCaptureAccess() || CGRequestScreenCaptureAccess();
                if (!granted)
                    LOG_WARNING() << "Desktop capture: macOS has not allowed screen recording for Driscord";
                return granted;
            }();
            (void) allowed;
        }

        std::unique_ptr<webrtc::DesktopCapturer> with_cursor(std::unique_ptr<webrtc::DesktopCapturer> capturer,
                                                             const webrtc::DesktopCaptureOptions& options) {
            if (!capturer)
                return nullptr;
            return std::make_unique<webrtc::DesktopAndCursorComposer>(std::move(capturer), options);
        }
    } // namespace

    bool DesktopVideoSource::portal_available() { return false; }

    std::optional<uint32_t> DesktopVideoSource::window_process(int64_t window_id) {
        const CFArrayRef windows =
            CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, static_cast<CGWindowID>(window_id));
        if (!windows)
            return std::nullopt;
        std::optional<uint32_t> process;
        if (CFArrayGetCount(windows) > 0) {
            const auto info = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(windows, 0));
            const auto owner = static_cast<CFNumberRef>(CFDictionaryGetValue(info, kCGWindowOwnerPID));
            int pid = 0;
            if (owner && CFNumberGetValue(owner, kCFNumberIntType, &pid) && pid > 0)
                process = static_cast<uint32_t>(pid);
        }
        CFRelease(windows);
        return process;
    }

    void DesktopVideoSource::wait_until(Clock::time_point deadline) {
        // CGDisplayStream delivers IOSurface and damage updates on the capture thread's run loop.
        for (auto now = Clock::now(); now < deadline && !should_wake_capture(); now = Clock::now()) {
            const auto remaining = std::chrono::duration<double>(deadline - now).count();
            if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, remaining, false) == kCFRunLoopRunFinished) {
                wait_until_cv(deadline);
                return;
            }
        }
    }

    std::unique_ptr<webrtc::DesktopCapturer>
    DesktopVideoSource::make_capturer(DesktopCaptureKind kind, [[maybe_unused]] WindowCaptureMethod window_method) {
        request_screen_capture_access();
        auto options = webrtc::DesktopCaptureOptions::CreateDefault();
        switch (kind) {
            case DesktopCaptureKind::Screen:
                return with_cursor(webrtc::DesktopCapturer::CreateScreenCapturer(options), options);
            case DesktopCaptureKind::Window:
                return with_cursor(webrtc::DesktopCapturer::CreateWindowCapturer(options), options);
            case DesktopCaptureKind::Portal:
                return nullptr;
        }
        LOG_ERROR() << "Desktop capture: unknown kind " << static_cast<int>(kind);
        return nullptr;
    }

    void DesktopVideoSource::run_capture(DesktopCaptureKind kind,
                                         webrtc::DesktopCapturer::SourceId source_id,
                                         int max_fps,
                                         WindowCaptureMethod window_method,
                                         const std::function<void(bool)>& ready) {
        request_screen_capture_access();
        CFRunLoopRef run_loop = CFRunLoopGetCurrent();
        if (run_loop) {
            CFRetain(run_loop);
        }
        struct WakeGuard {
            DesktopVideoSource& source;
            CFRunLoopRef loop;
            ~WakeGuard() {
                source.set_wake_handler({});
                if (loop) {
                    CFRelease(loop);
                }
            }
        } wake_guard{*this, run_loop};
        if (run_loop) {
            set_wake_handler([run_loop] { CFRunLoopStop(run_loop); });
        }
        const auto webrtc_capturer = [&]() -> std::unique_ptr<webrtc::DesktopCapturer> {
            auto started = [kind, window_method] {
                switch (kind) {
                    case DesktopCaptureKind::Screen: {
                        auto options = webrtc::DesktopCaptureOptions::CreateDefault();
                        options.set_allow_sck_capturer(true);
                        options.set_allow_iosurface(true);
                        options.set_prefer_cursor_embedded(true);
                        return with_cursor(webrtc::DesktopCapturer::CreateScreenCapturer(options), options);
                    }
                    case DesktopCaptureKind::Window:
                    case DesktopCaptureKind::Portal:
                        return make_capturer(kind, window_method);
                }
                LOG_ERROR() << "Desktop capture: unknown kind " << static_cast<int>(kind);
                return std::unique_ptr<webrtc::DesktopCapturer>{};
            }();
            if (!started || !started->SelectSource(source_id))
                return nullptr;
            started->SetMaxFrameRate(static_cast<uint32_t>(max_fps));
            started->Start(this);
            return started;
        };
        const auto video_toolbox = [this](GpuDeviceRequest request) {
            const auto device = gpu_device_ ? gpu_device_(request) : std::nullopt;
            return device && device->backend == HardwareBackend::VideoToolbox;
        };
        std::unique_ptr<SckCapture> sck;
        if (kind == DesktopCaptureKind::Screen && video_toolbox(GpuDeviceRequest::Probe)) {
            const auto [max_width, max_height] = [this] {
                std::scoped_lock lock(mutex_);
                return frame_.max_resolution;
            }();
            auto started = SckCapture::start(source_id, {max_width, max_height}, max_fps);
            if (started) {
                sck = std::move(*started);
                LOG_INFO() << "Screen capture: ScreenCaptureKit 420v into VideoToolbox";
            } else {
                LOG_INFO() << "Screen capture: WebRTC capturer, " << started.error();
            }
        }
        std::unique_ptr<webrtc::DesktopCapturer> capturer;
        if (!sck) {
            capturer = webrtc_capturer();
            if (!capturer) {
                ready(false);
                report_error("Google WebRTC desktop capturer or source is unavailable");
                return;
            }
        }
        ready(true);
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> latest;
        bool readback_failed = false;
        CvPreviewTransfer transfer;
        const auto read_preview = [&](PreviewMode mode, webrtc::VideoFrameBuffer& frame, int64_t timestamp_us) {
            const auto size = preview_size(mode, frame.width(), frame.height());
            if (size.width <= 1 || size.height <= 1)
                return;
            const int row_bytes = size.width * 4;
            auto pixels = acquire_preview_pixels(static_cast<size_t>(row_bytes) * size.height);
            const auto* native = CvPixelFrameBuffer::from(frame);
            if (!native || !transfer.read(*native, size, *pixels)) {
                const auto view = size.width == frame.width() && size.height == frame.height()
                                      ? webrtc::scoped_refptr<webrtc::VideoFrameBuffer>(&frame)
                                      : frame.Scale(size.width, size.height);
                std::array types{webrtc::VideoFrameBuffer::Type::kNV12};
                const auto mapped = view ? view->GetMappedFrameBuffer(types) : nullptr;
                const auto* nv12 = mapped ? mapped->GetNV12() : nullptr;
                if (!nv12 || libyuv::NV12ToARGBMatrix(nv12->DataY(),
                                                      nv12->StrideY(),
                                                      nv12->DataUV(),
                                                      nv12->StrideUV(),
                                                      pixels->data(),
                                                      row_bytes,
                                                      &libyuv::kYuvH709Constants,
                                                      size.width,
                                                      size.height) != 0) {
                    if (!std::exchange(readback_failed, true))
                        LOG_WARNING() << "Screen capture: cannot read the ScreenCaptureKit frame for the preview";
                    return;
                }
            }
            publish_preview(mode,
                            BgraVideoFrameView{
                                .data = pixels->data(),
                                .stride = row_bytes,
                                .width = size.width,
                                .height = size.height,
                                .timestamp_us = timestamp_us,
                                .keep_alive = pixels,
                            });
        };
        const auto preview = [&](webrtc::VideoFrameBuffer& frame, int64_t timestamp_us, bool fresh) {
            const auto local = local_preview_.mode.load();
            if (preview_due(local, timestamp_us, fresh)) {
                if (const auto* pixels = CvPixelFrameBuffer::from(frame))
                    publish_preview(local, pixels->gpu_view(timestamp_us));
                else
                    read_preview(local, frame, timestamp_us);
            }
            if (preview_due(PreviewMode::Remote, timestamp_us, fresh))
                read_preview(PreviewMode::Remote, frame, timestamp_us);
        };
        const std::function<void()> sck_probe = [&] {
            const auto now = CaptureHold::Clock::now();
            webrtc::scoped_refptr<webrtc::VideoFrameBuffer> frame;
            const auto result = sck->poll(frame);
            switch (result) {
                case SckCapture::Poll::Frame: {
                    latest = frame;
                    hold_.on_live(now);
                    const auto timestamp_us = webrtc::TimeMicros();
                    (void) submit_native(frame, timestamp_us);
                    preview(*frame, timestamp_us, true);
                    return;
                }
                case SckCapture::Poll::NoFrame: {
                    if (!latest) {
                        hold_.on_unavailable(now);
                        return;
                    }
                    hold_.on_live(now);
                    const auto timestamp_us = webrtc::TimeMicros();
                    preview(*latest, timestamp_us, false);
                    repeat_idle_frame(timestamp_us, latest);
                    return;
                }
                case SckCapture::Poll::Failed:
                    LOG_WARNING() << "Screen capture: ScreenCaptureKit failed; capturing with the WebRTC capturer";
                    sck.reset();
                    latest = nullptr;
                    return;
            }
            LOG_ERROR() << "Screen capture: no ScreenCaptureKit result " << static_cast<int>(result);
        };
        const std::function<void()> cpu_probe = [&capturer] { capturer->CaptureFrame(); };
        // ScreenCaptureKit paces samples on its dispatch queue. Wake on a fresh
        // frame while keeping the run loop for the WebRTC fallback capturer.
        const std::function<bool(Clock::time_point)> wait_for_frame = [&](auto deadline) {
            if (should_wake_capture())
                return false;
            if (sck)
                return sck->wait_until(deadline);
            wait_until(deadline);
            return false;
        };
        auto deadline = Clock::now();
        do {
            if (sck && !video_toolbox(GpuDeviceRequest::Snapshot)) {
                LOG_INFO()
                    << "Screen capture: VideoToolbox encoding is off or lost; capturing with the WebRTC capturer";
                sck.reset();
                latest = nullptr;
            }
            if (!sck && !capturer) {
                capturer = webrtc_capturer();
                if (!capturer) {
                    OnCaptureResult(webrtc::DesktopCapturer::Result::ERROR_PERMANENT, nullptr);
                    break;
                }
            }
            if (!capture_tick(sck ? sck_probe : cpu_probe, false, max_fps, deadline, wait_for_frame))
                break;
        } while (true);
    }

} // namespace driscord::media::detail

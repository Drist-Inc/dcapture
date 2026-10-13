#include "media/video/screen/video_source.hpp"

#include "modules/desktop_capture/desktop_capture_options.h"
#include "modules/desktop_capture/desktop_frame.h"
#include "utils/log.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>

namespace driscord::media::detail {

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
    } // namespace

    bool DesktopVideoSource::portal_available() { return false; }

    void DesktopVideoSource::wait_until(std::chrono::steady_clock::time_point deadline) {
        // CGDisplayStream delivers IOSurface and damage updates on the capture thread's run loop.
        for (auto now = std::chrono::steady_clock::now(); now < deadline; now = std::chrono::steady_clock::now()) {
            const auto remaining = std::chrono::duration<double>(deadline - now).count();
            if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, remaining, false) == kCFRunLoopRunFinished) {
                std::this_thread::sleep_until(deadline);
                return;
            }
        }
    }

    std::unique_ptr<webrtc::DesktopCapturer>
    DesktopVideoSource::make_capturer(DesktopCaptureKind kind,
                                      [[maybe_unused]] WindowCaptureMethod window_method,
                                      [[maybe_unused]] std::function<void(const webrtc::DesktopFrame&)> on_preview) {
        request_screen_capture_access();
        auto options = webrtc::DesktopCaptureOptions::CreateDefault();
        switch (kind) {
            case DesktopCaptureKind::Screen:
                return webrtc::DesktopCapturer::CreateScreenCapturer(options);
            case DesktopCaptureKind::Window:
                return webrtc::DesktopCapturer::CreateWindowCapturer(options);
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
        auto capturer = [kind, window_method] {
            switch (kind) {
                case DesktopCaptureKind::Screen: {
                    // SCK uses the listed display ID but cannot enumerate sources or capture a synchronous thumbnail.
                    auto options = webrtc::DesktopCaptureOptions::CreateDefault();
                    options.set_allow_sck_capturer(true);
                    options.set_allow_iosurface(true);
                    return webrtc::DesktopCapturer::CreateScreenCapturer(options);
                }
                case DesktopCaptureKind::Window:
                case DesktopCaptureKind::Portal:
                    return make_capturer(kind, window_method);
            }
            LOG_ERROR() << "Desktop capture: unknown kind " << static_cast<int>(kind);
            return std::unique_ptr<webrtc::DesktopCapturer>{};
        }();
        if (!capturer) {
            ready(false);
            report_error("Google WebRTC desktop capturer is unavailable");
            return;
        }
        if (!capturer->SelectSource(source_id)) {
            ready(false);
            report_error("Google WebRTC desktop source selection failed");
            return;
        }
        capturer->SetMaxFrameRate(static_cast<uint32_t>(max_fps));
        capturer->Start(this);
        ready(true);
        auto deadline = std::chrono::steady_clock::now();
        while (capture_tick([&capturer] { capturer->CaptureFrame(); }, false, max_fps, deadline)) {
        }
    }

} // namespace driscord::media::detail

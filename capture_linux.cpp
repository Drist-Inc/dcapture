#include "media/video/screen/video_source.hpp"

#include "modules/desktop_capture/desktop_capture_options.h"
#include "modules/desktop_capture/desktop_frame.h"
#include "utils/log.hpp"

#if defined(WEBRTC_USE_PIPEWIRE)
#include "modules/desktop_capture/linux/wayland/base_capturer_pipewire.h"
#include <glib.h>
#endif
#if defined(WEBRTC_USE_X11)
#include "modules/desktop_capture/linux/x11/shared_x_display.h"
#include "modules/desktop_capture/linux/x11/x_error_trap.h"
#include <X11/Xlib.h>
#endif

namespace {
#if defined(WEBRTC_USE_X11)
    bool window_hidden(int64_t window_id, const webrtc::scoped_refptr<webrtc::SharedXDisplay>& display) {
        if (!display)
            return false;
        XWindowAttributes attributes{};
        webrtc::XErrorTrap error_trap(display->display());
        const Status found = XGetWindowAttributes(display->display(), static_cast<::Window>(window_id), &attributes);
        return error_trap.GetLastErrorAndDisable() == 0 && found != 0 && attributes.map_state != IsViewable;
    }
#endif
#if defined(WEBRTC_USE_PIPEWIRE)
    class CaptureThreadContext final {
    public:
        CaptureThreadContext()
            : context_(g_main_context_new()) {
            g_main_context_push_thread_default(context_);
        }

        ~CaptureThreadContext() {
            dispatch_pending();
            g_main_context_pop_thread_default(context_);
            g_main_context_unref(context_);
        }

        CaptureThreadContext(const CaptureThreadContext&) = delete;
        CaptureThreadContext& operator=(const CaptureThreadContext&) = delete;

        void dispatch_pending() noexcept {
            while (g_main_context_iteration(context_, FALSE)) {
            }
        }

    private:
        GMainContext* context_;
    };
#endif
} // namespace

namespace driscord::media::detail {

    void DesktopVideoSource::wait_until(std::chrono::steady_clock::time_point deadline) {
        std::this_thread::sleep_until(deadline);
    }

    bool DesktopVideoSource::portal_available() {
#if defined(WEBRTC_USE_PIPEWIRE)
        return webrtc::BaseCapturerPipeWire::IsSupported();
#else
        return false;
#endif
    }

    std::unique_ptr<webrtc::DesktopCapturer>
    DesktopVideoSource::make_capturer(DesktopCaptureKind kind,
                                      [[maybe_unused]] WindowCaptureMethod window_method,
                                      [[maybe_unused]] std::function<void(const webrtc::DesktopFrame&)> on_preview) {
        auto options = webrtc::DesktopCaptureOptions::CreateDefault();
        switch (kind) {
            case DesktopCaptureKind::Screen:
                options.set_use_update_notifications(true);
                return webrtc::DesktopCapturer::CreateScreenCapturer(options);
            case DesktopCaptureKind::Window:
                return webrtc::DesktopCapturer::CreateWindowCapturer(options);
            case DesktopCaptureKind::Portal:
#if defined(WEBRTC_USE_PIPEWIRE)
                options.set_allow_pipewire(true);
                options.set_prefer_cursor_embedded(true);
                return webrtc::DesktopCapturer::CreateGenericCapturer(options);
#else
                return nullptr;
#endif
        }
        LOG_ERROR() << "Desktop capture: unknown kind " << static_cast<int>(kind);
        return nullptr;
    }

    void DesktopVideoSource::run_capture(DesktopCaptureKind kind,
                                         webrtc::DesktopCapturer::SourceId source_id,
                                         int max_fps,
                                         WindowCaptureMethod window_method,
                                         const std::function<void(bool)>& ready) {
#if defined(WEBRTC_USE_PIPEWIRE)
        CaptureThreadContext context;
#endif
        auto capturer = make_capturer(kind, window_method);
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
#if defined(WEBRTC_USE_X11)
        const auto display = kind == DesktopCaptureKind::Window ? webrtc::SharedXDisplay::CreateDefault() : nullptr;
#endif
        auto deadline = std::chrono::steady_clock::now();
        do {
#if defined(WEBRTC_USE_PIPEWIRE)
            context.dispatch_pending();
#endif
            bool hidden = false;
#if defined(WEBRTC_USE_X11)
            hidden = kind == DesktopCaptureKind::Window && window_hidden(source_id, display);
#endif
            if (!capture_tick([&capturer] { capturer->CaptureFrame(); }, hidden, max_fps, deadline)) {
                break;
            }
        } while (true);
    }

} // namespace driscord::media::detail

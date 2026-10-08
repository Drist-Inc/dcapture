#include "media/video/screen/video_source.hpp"

#include "modules/desktop_capture/desktop_and_cursor_composer.h"
#include "modules/desktop_capture/desktop_capture_options.h"
#include "modules/desktop_capture/desktop_frame.h"
#include "utils/log.hpp"

#include <dwmapi.h>
#include <objbase.h>
#include <windows.h>

namespace {
    bool window_hidden(int64_t window_id) {
        const auto window = reinterpret_cast<HWND>(static_cast<intptr_t>(window_id));
        if (!IsWindow(window))
            return false;
        if (IsIconic(window) || !IsWindowVisible(window))
            return true;
        DWORD cloaked = 0;
        return SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
    }
    class CaptureThreadContext final {
    public:
        CaptureThreadContext()
            : initialized_(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}

        ~CaptureThreadContext() {
            if (initialized_) {
                CoUninitialize();
            }
        }

        CaptureThreadContext(const CaptureThreadContext&) = delete;
        CaptureThreadContext& operator=(const CaptureThreadContext&) = delete;

    private:
        bool initialized_;
    };

    using namespace driscord::media;

    std::unique_ptr<webrtc::DesktopCapturer> make_raw_capturer(DesktopCaptureKind kind,
                                                               [[maybe_unused]] WindowCaptureMethod window_method,
                                                               webrtc::DesktopCaptureOptions& options) {
        switch (kind) {
            case DesktopCaptureKind::Screen:
#if defined(RTC_ENABLE_WIN_WGC)
                options.set_allow_wgc_screen_capturer(window_method == WindowCaptureMethod::Wgc);
#endif
                return webrtc::DesktopCapturer::CreateScreenCapturer(options);
            case DesktopCaptureKind::Window:
#if defined(RTC_ENABLE_WIN_WGC)
                options.set_allow_wgc_window_capturer(window_method == WindowCaptureMethod::Wgc);
#endif
                return webrtc::DesktopCapturer::CreateWindowCapturer(options);
            case DesktopCaptureKind::Portal:
                return nullptr;
        }
        LOG_ERROR() << "Desktop capture: unknown kind " << static_cast<int>(kind);
        return nullptr;
    }
} // namespace

namespace driscord::media::detail {

    bool DesktopVideoSource::portal_available() { return false; }

    void DesktopVideoSource::wait_until(std::chrono::steady_clock::time_point deadline) {
        const auto remaining = deadline - std::chrono::steady_clock::now();
        if (remaining <= std::chrono::steady_clock::duration::zero()) {
            return;
        }
        LARGE_INTEGER due{};
        due.QuadPart =
            -std::chrono::duration_cast<std::chrono::duration<LONGLONG, std::ratio<1, 10'000'000>>>(remaining).count();
        const HANDLE timer =
            CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        const bool waited = timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) &&
                            WaitForSingleObject(timer, INFINITE) == WAIT_OBJECT_0;
        if (timer) {
            CloseHandle(timer);
        }
        if (!waited) {
            std::this_thread::sleep_until(deadline);
        }
    }

    std::unique_ptr<webrtc::DesktopCapturer> DesktopVideoSource::make_capturer(DesktopCaptureKind kind,
                                                                               WindowCaptureMethod window_method) {
        auto options = webrtc::DesktopCaptureOptions::CreateDefault();
        options.set_prefer_cursor_embedded(true);
        auto capturer = make_raw_capturer(kind, window_method, options);
        if (!capturer)
            return nullptr;
        return std::make_unique<webrtc::DesktopAndCursorComposer>(std::move(capturer), options);
    }

    void DesktopVideoSource::run_capture(DesktopCaptureKind kind,
                                         webrtc::DesktopCapturer::SourceId source_id,
                                         int max_fps,
                                         WindowCaptureMethod window_method,
                                         const std::function<void(bool)>& ready) {
        CaptureThreadContext context;
        struct WindowCaptureCallback final : webrtc::DesktopCapturer::Callback {
            enum class Fallback
            {
                Unavailable,
                Available,
                Requested
            };
            DesktopVideoSource& source;
            Fallback fallback = Fallback::Unavailable;

            explicit WindowCaptureCallback(DesktopVideoSource& value)
                : source(value) {}

            void OnCaptureResult(webrtc::DesktopCapturer::Result result,
                                 std::unique_ptr<webrtc::DesktopFrame> frame) override {
                if (result == webrtc::DesktopCapturer::Result::ERROR_PERMANENT && fallback == Fallback::Available) {
                    fallback = Fallback::Requested;
                    return;
                }
                source.OnCaptureResult(result, std::move(frame));
            }
        } callback(*this);
#if defined(RTC_ENABLE_WIN_WGC)
        if (kind == DesktopCaptureKind::Screen ||
            (kind == DesktopCaptureKind::Window && window_method == WindowCaptureMethod::Wgc)) {
            callback.fallback = WindowCaptureCallback::Fallback::Available;
        }
#endif
        auto capturer =
            make_capturer(kind, kind == DesktopCaptureKind::Screen ? WindowCaptureMethod::Wgc : window_method);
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
        capturer->Start(&callback);
        ready(true);
        auto deadline = std::chrono::steady_clock::now();
        do {
            if (callback.fallback == WindowCaptureCallback::Fallback::Requested) {
                callback.fallback = WindowCaptureCallback::Fallback::Unavailable;
                LOG_WARNING() << "Windows Graphics Capture failed; capturing the desktop source with GDI";
                capturer = make_capturer(kind, WindowCaptureMethod::Gdi);
                if (!capturer || !capturer->SelectSource(source_id)) {
                    OnCaptureResult(webrtc::DesktopCapturer::Result::ERROR_PERMANENT, nullptr);
                    break;
                }
                capturer->SetMaxFrameRate(static_cast<uint32_t>(max_fps));
                capturer->Start(&callback);
            }
            if (!capture_tick(*capturer,
                              kind == DesktopCaptureKind::Window && window_hidden(source_id),
                              max_fps,
                              deadline)) {
                break;
            }
        } while (true);
    }

} // namespace driscord::media::detail

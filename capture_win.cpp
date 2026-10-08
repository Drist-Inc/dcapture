#include "media/video/screen/capture_preview.hpp"
#include "media/video/screen/video_source.hpp"

#include "media/video/gpu/d3d11_device_win.hpp"
#include "media/video/gpu/frame_geometry.hpp"
#include "media/video/screen/wgc_texture_capture_win.hpp"

#include "modules/desktop_capture/desktop_and_cursor_composer.h"
#include "modules/desktop_capture/desktop_capture_options.h"
#include "modules/desktop_capture/desktop_frame.h"
#include "rtc_base/time_utils.h"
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

    std::unique_ptr<webrtc::DesktopCapturer>
    DesktopVideoSource::make_capturer(DesktopCaptureKind kind,
                                      WindowCaptureMethod window_method,
                                      std::function<void(const webrtc::DesktopFrame&)> on_preview) {
        auto options = webrtc::DesktopCaptureOptions::CreateDefault();
        options.set_prefer_cursor_embedded(false);
        auto capturer = make_raw_capturer(kind, window_method, options);
        if (!capturer)
            return nullptr;
        capturer = std::make_unique<webrtc::DesktopAndCursorComposer>(std::move(capturer), options);
        if (on_preview)
            capturer = make_preview_capturer(std::move(capturer), std::move(on_preview));
        return capturer;
    }

    void DesktopVideoSource::run_capture(DesktopCaptureKind kind,
                                         webrtc::DesktopCapturer::SourceId source_id,
                                         int max_fps,
                                         WindowCaptureMethod window_method,
                                         const std::function<void(bool)>& ready) {
        CaptureThreadContext context;
        struct WindowCaptureCallback final : webrtc::DesktopCapturer::Callback {
            enum class Output
            {
                Track,
                Preview
            };
            enum class Fallback
            {
                Unavailable,
                Available,
                Requested,
                Failed
            };
            DesktopVideoSource& source;
            Output output = Output::Track;
            Fallback fallback = Fallback::Unavailable;

            explicit WindowCaptureCallback(DesktopVideoSource& value)
                : source(value) {}

            void OnCaptureResult(webrtc::DesktopCapturer::Result result,
                                 std::unique_ptr<webrtc::DesktopFrame> frame) override {
                if (result == webrtc::DesktopCapturer::Result::ERROR_PERMANENT && fallback == Fallback::Available) {
                    fallback = Fallback::Requested;
                    return;
                }
                if (output == Output::Track)
                    source.OnCaptureResult(result, std::move(frame));
            }
        } callback(*this);
        const auto on_preview = [this](const webrtc::DesktopFrame& frame) {
            if (frame.data() && frame.size().width() > 0 && frame.size().height() > 0 && frame.stride() > 0)
                publish_preview(
                    std::span<const uint8_t>(frame.data(), static_cast<size_t>(frame.stride()) * frame.size().height()),
                    frame.size().width(),
                    frame.size().height(),
                    frame.stride(),
                    webrtc::TimeMicros());
        };
        const auto cpu_capturer = [&]() -> std::unique_ptr<webrtc::DesktopCapturer> {
#if defined(RTC_ENABLE_WIN_WGC)
            if (kind == DesktopCaptureKind::Screen ||
                (kind == DesktopCaptureKind::Window && window_method == WindowCaptureMethod::Wgc))
                callback.fallback = WindowCaptureCallback::Fallback::Available;
#endif
            auto started = make_capturer(kind,
                                         kind == DesktopCaptureKind::Screen ? WindowCaptureMethod::Wgc : window_method,
                                         on_preview);
            if (!started || !started->SelectSource(source_id)) {
                return nullptr;
            }
            started->SetMaxFrameRate(static_cast<uint32_t>(max_fps));
            started->Start(&callback);
            return started;
        };
        const auto device = gpu_device_ ? gpu_device_() : nullptr;
        std::unique_ptr<WgcTextureCapture> textures;
        if (choose_capture_route(device != nullptr, WgcTextureCapture::supported(), kind, window_method) ==
            CaptureRoute::Textures) {
            auto started = WgcTextureCapture::start(device, kind, source_id);
            if (started) {
                textures = std::move(*started);
                LOG_INFO() << "Screen capture: Windows Graphics Capture into Direct3D 11 textures on " << device->name;
            } else {
                LOG_INFO() << "Screen capture: CPU path, " << started.error();
            }
        }
        std::unique_ptr<webrtc::DesktopCapturer> capturer;
        if (!textures) {
            capturer = cpu_capturer();
            if (!capturer) {
                ready(false);
                report_error("Google WebRTC desktop capturer or source is unavailable");
                return;
            }
        }
        ready(true);
        bool texture_seen = false;
        const std::function<void()> texture_probe = [&] {
            // Preserve the capture's RGB pixels and cursor without reading back
            // the encoder's YUV textures.
            if (capturer)
                capturer->CaptureFrame();
            const auto now = CaptureHold::Clock::now();
            webrtc::scoped_refptr<D3d11FrameBuffer> frame;
            switch (textures->poll(frame)) {
                case WgcTextureCapture::Poll::Frame:
                    texture_seen = true;
                    if (frame->width() <= 1 && frame->height() <= 1) {
                        hold_.on_hidden();
                        return;
                    }
                    hold_.on_live(now);
                    (void) submit_native(frame, webrtc::TimeMicros(), Preview::Skip);
                    return;
                case WgcTextureCapture::Poll::NoFrame:
                    if (!texture_seen) {
                        hold_.on_unavailable(now);
                        return;
                    }
                    hold_.on_live(now);
                    repeat_held_frame(webrtc::TimeMicros());
                    return;
                case WgcTextureCapture::Poll::Failed:
                    textures.reset();
                    return;
            }
            LOG_ERROR() << "texture_probe: no result";
        };
        const std::function<void()> cpu_probe = [&] { capturer->CaptureFrame(); };
        auto deadline = std::chrono::steady_clock::now();
        do {
            if (textures && (!gpu_device_ || !gpu_device_())) {
                LOG_INFO() << "Screen capture: hardware video encoding is off or lost; capturing on the CPU";
                textures.reset();
            }
            callback.output = textures ? WindowCaptureCallback::Output::Preview : WindowCaptureCallback::Output::Track;
            if (textures && !preview_enabled_) {
                capturer.reset();
                callback.fallback = WindowCaptureCallback::Fallback::Available;
            } else if (textures && !capturer && callback.fallback != WindowCaptureCallback::Fallback::Failed) {
                capturer = cpu_capturer();
                if (!capturer) {
                    callback.fallback = WindowCaptureCallback::Fallback::Failed;
                    report_error("The local RGB preview capturer is unavailable");
                }
            }
            if (!textures && !capturer) {
                LOG_WARNING() << "Screen capture: Direct3D 11 textures failed; capturing on the CPU";
                capturer = cpu_capturer();
                if (!capturer) {
                    OnCaptureResult(webrtc::DesktopCapturer::Result::ERROR_PERMANENT, nullptr);
                    break;
                }
            }
            if (capturer && callback.fallback == WindowCaptureCallback::Fallback::Requested) {
                callback.fallback = WindowCaptureCallback::Fallback::Unavailable;
                LOG_WARNING() << "Windows Graphics Capture failed; capturing the desktop source with GDI";
                capturer = make_capturer(kind, WindowCaptureMethod::Gdi, on_preview);
                if (!capturer || !capturer->SelectSource(source_id)) {
                    capturer.reset();
                    if (!textures) {
                        OnCaptureResult(webrtc::DesktopCapturer::Result::ERROR_PERMANENT, nullptr);
                        break;
                    }
                    callback.fallback = WindowCaptureCallback::Fallback::Failed;
                    report_error("The local RGB preview fallback is unavailable");
                } else {
                    capturer->SetMaxFrameRate(static_cast<uint32_t>(max_fps));
                    capturer->Start(&callback);
                }
            }
            if (!capture_tick(textures ? texture_probe : cpu_probe,
                              kind == DesktopCaptureKind::Window && window_hidden(source_id),
                              max_fps,
                              deadline)) {
                break;
            }
        } while (true);
    }

} // namespace driscord::media::detail

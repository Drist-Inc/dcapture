#include "media/video/screen/capture_preview.hpp"
#include "media/video/screen/video_source.hpp"

#include "media/audio/system/process_win.hpp"
#include "media/video/codecs/hardware_encoding.hpp"
#include "media/video/gpu/d3d11_device_win.hpp"
#include "media/video/gpu/d3d11_frame_buffer_win.hpp"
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

#include <format>
#include <iterator>
#include <optional>
#include <string_view>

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

    std::optional<DWORD> core_window_process(HWND frame, DWORD frame_process) {
        struct Search {
            DWORD frame_process;
            std::optional<DWORD> app;
        } search{.frame_process = frame_process, .app = std::nullopt};
        EnumChildWindows(
            frame,
            [](HWND child, LPARAM param) -> BOOL {
                auto& found = *reinterpret_cast<Search*>(param);
                wchar_t name[64]{};
                DWORD process = 0;
                if (GetClassNameW(child, name, static_cast<int>(std::size(name))) > 0 &&
                    std::wstring_view(name) == L"Windows.UI.Core.CoreWindow" &&
                    GetWindowThreadProcessId(child, &process) != 0 && process != 0 && process != found.frame_process) {
                    found.app = process;
                    return FALSE;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&search));
        return search.app;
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

    std::optional<uint32_t> DesktopVideoSource::window_process(int64_t window_id) {
        const auto window = reinterpret_cast<HWND>(static_cast<intptr_t>(window_id));
        DWORD process = 0;
        if (GetWindowThreadProcessId(window, &process) == 0 || process == 0)
            return std::nullopt;
        if (application_frame_host(process)) {
            const auto app = core_window_process(window, process);
            if (!app)
                return std::nullopt;
            process = *app;
        }
        return app_root_process(process);
    }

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
#if defined(RTC_ENABLE_WIN_WGC)
        options.set_allow_wgc_zero_hertz(true);
#endif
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
        const auto on_preview = [this](const webrtc::DesktopFrame& frame) {
            if (frame.data() && frame.size().width() > 1 && frame.size().height() > 1 && frame.stride() > 0)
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
        const auto hardware = gpu_device_ ? gpu_device_() : std::nullopt;
        const auto device = hardware ? hardware->d3d : nullptr;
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
        webrtc::scoped_refptr<D3d11FrameBuffer> latest_native_frame;
        std::unique_ptr<D3d11PreviewReader> preview_reader;
        uint64_t preview_refresh_generation = preview_refresh_generation_;
        bool preview_failed = false;
        bool gpu_preview_failed = false;
        const auto complete_preview = [&](std::expected<std::optional<BgraVideoFrameView>, HRESULT> preview) {
            if (!preview) {
                LOG_WARNING() << "Screen capture: Direct3D 11 RGB preview failed; disabling the preview";
                preview_reader.reset();
                preview_failed = true;
            } else if (*preview) {
                publish_preview(std::move(**preview));
            }
        };
        const auto draw_preview =
            [&](const D3d11FrameBuffer& frame, int64_t timestamp_us, D3d11PreviewReader::Mode mode) {
                auto drawn = preview_reader->draw(frame, timestamp_us, mode);
                if (drawn) {
                    if (*drawn)
                        publish_preview(std::move(**drawn));
                    return;
                }
                LOG_WARNING() << "Screen capture: Direct3D 11 GPU preview failed ("
                              << std::format("0x{:08X}", static_cast<unsigned long>(drawn.error()))
                              << "); reading the preview back to the CPU";
                gpu_preview_failed = true;
                complete_preview(preview_reader->poll(frame, timestamp_us, mode));
            };
        const auto queue_preview = [&](const D3d11FrameBuffer& frame, int64_t timestamp_us) {
            if (preview_failed || !preview_due(timestamp_us))
                return;
            const auto mode = preview_mode_.load();
            const auto reader_mode = [mode]() -> std::optional<D3d11PreviewReader::Mode> {
                switch (mode) {
                    case PreviewMode::Remote:
                        return D3d11PreviewReader::Mode::Remote;
                    case PreviewMode::Bounded:
                    case PreviewMode::BoundedAndRemote:
                        return D3d11PreviewReader::Mode::Bounded;
                    case PreviewMode::FullResolution:
                    case PreviewMode::FullResolutionAndRemote:
                        return D3d11PreviewReader::Mode::FullResolution;
                    case PreviewMode::Disabled:
                        return std::nullopt;
                }
                LOG_ERROR() << "queue_preview: invalid preview mode " << static_cast<int>(mode);
                return std::nullopt;
            }();
            if (!reader_mode)
                return;
            if (!preview_reader)
                preview_reader = std::make_unique<D3d11PreviewReader>(device);
            const auto route =
                gpu_preview_failed
                    ? PreviewRoute::Cpu
                    : choose_preview_route(mode, luid_value(device->luid), render_adapter_ ? render_adapter_() : 0);
            switch (route) {
                case PreviewRoute::Gpu:
                    draw_preview(frame, timestamp_us, *reader_mode);
                    return;
                case PreviewRoute::Cpu:
                    complete_preview(preview_reader->poll(frame, timestamp_us, *reader_mode));
                    return;
            }
            LOG_ERROR() << "queue_preview: invalid preview route " << static_cast<int>(route);
        };
        const std::function<void()> texture_probe = [&] {
            const auto now = CaptureHold::Clock::now();
            webrtc::scoped_refptr<D3d11FrameBuffer> frame;
            switch (textures->poll(frame)) {
                case WgcTextureCapture::Poll::Frame:
                    if (frame->width() <= 1 && frame->height() <= 1) {
                        hold_.on_hidden();
                        return;
                    }
                    latest_native_frame = frame;
                    hold_.on_live(now);
                    {
                        const auto timestamp_us = webrtc::TimeMicros();
                        (void) submit_native(frame, timestamp_us);
                        queue_preview(*frame, timestamp_us);
                    }
                    return;
                case WgcTextureCapture::Poll::NoFrame:
                    if (!latest_native_frame) {
                        hold_.on_unavailable(now);
                        return;
                    }
                    hold_.on_live(now);
                    {
                        const auto timestamp_us = webrtc::TimeMicros();
                        if (!preview_reader && !preview_failed && preview_mode_ != PreviewMode::Disabled)
                            queue_preview(*latest_native_frame, timestamp_us);
                        repeat_idle_frame(timestamp_us, latest_native_frame);
                    }
                    return;
                case WgcTextureCapture::Poll::Failed:
                    textures.reset();
                    latest_native_frame = nullptr;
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
                latest_native_frame = nullptr;
            }
            const bool hidden = kind == DesktopCaptureKind::Window && window_hidden(source_id);
            const uint64_t refresh_generation = preview_refresh_generation_;
            if (refresh_generation != preview_refresh_generation) {
                preview_refresh_generation = refresh_generation;
                // A new visible sink needs one preview even when WGC has no new frame.
                preview_reader.reset();
                preview_failed = false;
            }
            if (!textures || preview_mode_ == PreviewMode::Disabled || hidden) {
                preview_reader.reset();
                preview_failed = false;
            } else if (preview_reader) {
                complete_preview(preview_reader->collect());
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
                    OnCaptureResult(webrtc::DesktopCapturer::Result::ERROR_PERMANENT, nullptr);
                    break;
                } else {
                    capturer->SetMaxFrameRate(static_cast<uint32_t>(max_fps));
                    capturer->Start(&callback);
                }
            }
            if (!capture_tick(textures ? texture_probe : cpu_probe, hidden, max_fps, deadline)) {
                break;
            }
        } while (true);
    }

} // namespace driscord::media::detail

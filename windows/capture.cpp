#include "media/video/screen/video_source.hpp"

#include "media/audio/system/process_win.hpp"
#include "media/media_config.hpp"
#include "media/video/codecs/hardware_encoding.hpp"
#include "media/video/gpu/frame_geometry.hpp"
#include "media/video/gpu/windows/d3d11_device.hpp"
#include "media/video/gpu/windows/d3d11_frame_buffer.hpp"
#include "media/video/screen/windows/wgc_texture_capture.hpp"

#include "modules/desktop_capture/desktop_and_cursor_composer.h"
#include "modules/desktop_capture/desktop_capture_options.h"
#include "modules/desktop_capture/desktop_frame.h"
#include "rtc_base/time_utils.h"
#include "utils/log.hpp"
#include "utils/metrics.hpp"

#include <dwmapi.h>
#include <objbase.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <string_view>

namespace {
    bool screen_trace_enabled() {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"DRISCORD_SCREEN_TRACE", value, static_cast<DWORD>(std::size(value))) == 1 &&
               value[0] == L'1';
    }

    bool dxgi_screen_trace_enabled() {
        wchar_t value[2]{};
        return screen_trace_enabled() &&
               GetEnvironmentVariableW(L"DRISCORD_SCREEN_TRACE_DXGI", value, static_cast<DWORD>(std::size(value))) ==
                   1 &&
               value[0] == L'1';
    }

    struct CaptureTrace {
        using Clock = utils::MetricsClock;

        explicit CaptureTrace(int fps)
            : max_fps(fps) {}

        ~CaptureTrace() { report(true); }

        const bool enabled = screen_trace_enabled();
        const int max_fps;
        Clock::time_point started = enabled ? Clock::now() : Clock::time_point{};
        std::optional<Clock::time_point> previous_tick;

        bool gpu = false;
        int preview_mode = 0;
        uint64_t ticks = 0;
        uint64_t frames = 0;
        uint64_t no_frame = 0;
        uint64_t failed = 0;
        uint64_t rejected = 0;

        utils::MillisecondSamples gap;
        utils::MillisecondSamples submit;

        void on_tick(bool textures, int mode) {
            if (!enabled)
                return;
            const auto now = Clock::now();
            if (previous_tick)
                gap.record(now - *previous_tick);

            previous_tick = now;
            ++ticks;
            gpu = textures;
            preview_mode = mode;
        }

        void report(bool force) {
            if (!enabled || !ticks)
                return;
            const auto now = Clock::now();
            if (!force && now - started < driscord::media::kScreenTraceInterval)
                return;

            const double seconds = utils::seconds(now - started);
            LOG_INFO() << std::format("Screen trace capture: seconds={:.2f} gpu={} max_fps={} preview_mode={} ticks={} "
                                      "tick_gap_avg_ms={:.3f} tick_gap_max_ms={:.3f} frames={} no_frame={} failed={} "
                                      "submit={} rejected={} submit_avg_ms={:.3f} submit_max_ms={:.3f}",
                                      seconds,
                                      gpu,
                                      max_fps,
                                      preview_mode,
                                      ticks,
                                      gap.average(),
                                      gap.max,
                                      frames,
                                      no_frame,
                                      failed,
                                      submit.count,
                                      rejected,
                                      submit.average(),
                                      submit.max);

            started = now;
            ticks = frames = no_frame = failed = rejected = 0;
            gap = submit = {};
            previous_tick.reset();
        }
    };

    bool window_minimized_or_cloaked(HWND window) {
        if (IsIconic(window))
            return true;
        DWORD cloaked = 0;
        return SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
    }

    std::optional<DWORD> core_window_process(HWND frame, DWORD frame_process) {
        struct Search {
            DWORD frame_process;
            std::optional<DWORD> app;
        } search{
            .frame_process = frame_process,
            .app = std::nullopt,
        };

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

    class Win32CaptureWaiter final {
    public:
        Win32CaptureWaiter() {
            timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!timer_) {
                timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
            }
            wake_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        }

        ~Win32CaptureWaiter() {
            if (wake_event_) {
                CloseHandle(wake_event_);
            }
            if (timer_) {
                CloseHandle(timer_);
            }
        }

        Win32CaptureWaiter(const Win32CaptureWaiter&) = delete;
        Win32CaptureWaiter& operator=(const Win32CaptureWaiter&) = delete;

        [[nodiscard]] bool ready() const noexcept { return timer_ != nullptr && wake_event_ != nullptr; }

        [[nodiscard]] HANDLE wake_handle() const noexcept { return wake_event_; }

        void signal() noexcept {
            if (wake_event_) {
                SetEvent(wake_event_);
            }
        }

        void reset_signal() noexcept {
            if (wake_event_) {
                ResetEvent(wake_event_);
            }
        }

        bool wait_until(utils::MetricsClock::time_point deadline) noexcept {
            const auto remaining = deadline - utils::MetricsClock::now();
            if (remaining <= utils::MetricsClock::duration::zero()) {
                return true;
            }
            LARGE_INTEGER due{};
            const auto ticks =
                std::chrono::duration_cast<std::chrono::duration<LONGLONG, std::ratio<1, 10'000'000>>>(remaining)
                    .count();
            due.QuadPart = -std::max<LONGLONG>(ticks, 1);
            if (!SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                return false;
            }
            const HANDLE handles[2] = {wake_event_, timer_};
            const DWORD result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            return result == WAIT_OBJECT_0 || result == WAIT_OBJECT_0 + 1;
        }

    private:
        HANDLE timer_ = nullptr;
        HANDLE wake_event_ = nullptr;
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
    using Clock = utils::MetricsClock;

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

    void DesktopVideoSource::wait_until(Clock::time_point deadline) {
        auto* waiter = static_cast<Win32CaptureWaiter*>(platform_waiter_);
        if (!waiter || !waiter->ready()) {
            wait_until_cv(deadline);
            return;
        }
        {
            std::scoped_lock lock(wake_mutex_);
            if (should_wake_capture()) {
                return;
            }
            waiter->reset_signal();
        }
        if (!waiter->wait_until(deadline)) {
            wait_until_cv(deadline);
        }
    }

    std::unique_ptr<webrtc::DesktopCapturer> DesktopVideoSource::make_capturer(DesktopCaptureKind kind,
                                                                               WindowCaptureMethod window_method) {
        auto options = webrtc::DesktopCaptureOptions::CreateDefault();
        options.set_prefer_cursor_embedded(false);
        if (kind == DesktopCaptureKind::Screen && dxgi_screen_trace_enabled()) {
            options.set_allow_directx_capturer(true);
            window_method = WindowCaptureMethod::Gdi;
        }
#if defined(RTC_ENABLE_WIN_WGC)
        options.set_allow_wgc_zero_hertz(true);
#endif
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
        Win32CaptureWaiter waiter;
        struct WaiterGuard {
            DesktopVideoSource& source;
            ~WaiterGuard() {
                source.set_wake_handler({});
                source.platform_waiter_ = nullptr;
            }
        } waiter_guard{*this};
        if (waiter.ready()) {
            platform_waiter_ = &waiter;
            set_wake_handler([&waiter] { waiter.signal(); });
        }
        CaptureTrace trace(max_fps);
        const bool dxgi_trace = kind == DesktopCaptureKind::Screen && dxgi_screen_trace_enabled();
        if (dxgi_trace)
            LOG_INFO() << "Screen trace: DXGI Desktop Duplication CPU diagnostic requested";
        struct WindowCaptureCallback final : webrtc::DesktopCapturer::Callback {
            enum class Fallback
            {
                Unavailable,
                Available,
                Requested
            };
            DesktopVideoSource& source;
            const bool trace_capturer;
            std::optional<uint32_t> last_capturer;
            Fallback fallback = Fallback::Unavailable;

            WindowCaptureCallback(DesktopVideoSource& value, bool trace)
                : source(value)
                , trace_capturer(trace) {}

            void OnCaptureResult(webrtc::DesktopCapturer::Result result,
                                 std::unique_ptr<webrtc::DesktopFrame> frame) override {
                if (trace_capturer && result == webrtc::DesktopCapturer::Result::SUCCESS && frame) {
                    const uint32_t id = frame->capturer_id();
                    if (!last_capturer || *last_capturer != id) {
                        LOG_INFO() << std::format("Screen trace: desktop capturer_id=0x{:08X}", id);
                        last_capturer = id;
                    }
                }
                if (result == webrtc::DesktopCapturer::Result::ERROR_PERMANENT && fallback == Fallback::Available) {
                    fallback = Fallback::Requested;
                    return;
                }
                source.OnCaptureResult(result, std::move(frame));
            }
        } callback(*this, trace.enabled);
        using Fallback = WindowCaptureCallback::Fallback;
        const auto start_cpu = [&](WindowCaptureMethod method) -> std::unique_ptr<webrtc::DesktopCapturer> {
            auto started = make_capturer(kind, method);
            if (!started || !started->SelectSource(source_id)) {
                return nullptr;
            }
            callback.fallback = method == WindowCaptureMethod::Wgc ? Fallback::Available : Fallback::Unavailable;
            started->SetMaxFrameRate(static_cast<uint32_t>(max_fps));
            started->Start(&callback);
            return started;
        };
        const auto cpu_capturer = [&] {
#if defined(RTC_ENABLE_WIN_WGC)
            if (!dxgi_trace && (kind == DesktopCaptureKind::Screen || window_method == WindowCaptureMethod::Wgc)) {
                if (auto started = start_cpu(WindowCaptureMethod::Wgc))
                    return started;
                LOG_WARNING() << "Windows Graphics Capture could not select the source, trying GDI";
            }
#endif
            return start_cpu(WindowCaptureMethod::Gdi);
        };
        const auto hardware = gpu_device_ ? gpu_device_(GpuDeviceRequest::Probe) : std::nullopt;
        auto device = hardware ? hardware->d3d : nullptr;
        std::unique_ptr<WgcTextureCapture> textures;
        if (!dxgi_trace &&
            choose_capture_route(device != nullptr, WgcTextureCapture::supported(), kind, window_method) ==
                CaptureRoute::Textures) {
            auto started = WgcTextureCapture::start(device, kind, source_id, max_fps);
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
        struct PreviewReader {
            std::unique_ptr<D3d11PreviewReader> reader;
            uint64_t generation = 0;
            PreviewMode mode = PreviewMode::Disabled;
            bool failed = false;
        };
        PreviewReader local, remote;
        bool gpu_preview_failed = false;
        std::optional<Clock::time_point> gpu_retry_at;
        std::optional<Clock::time_point> gpu_first_frame_deadline;
        std::optional<Clock::time_point> last_gpu_frame_at;
        int gpu_retry_attempts = 0;
        const auto schedule_gpu_retry = [&](const char* reason) {
            ++gpu_retry_attempts;
            if (gpu_retry_attempts <= kWgcGpuRetryMaxAttempts) {
                const int shift = std::min(gpu_retry_attempts - 1, 3);
                const auto delay = std::min(kWgcGpuRetryInterval * (1 << shift), kWgcGpuRetryMaxInterval);
                gpu_retry_at = Clock::now() + delay;
            } else {
                gpu_retry_at.reset();
                LOG_WARNING() << "Screen capture: WGC GPU capture recovery exhausted after " << kWgcGpuRetryMaxAttempts
                              << " attempts, staying on CPU (" << reason << ")";
            }
        };
        if (!textures && !dxgi_trace && device &&
            choose_capture_route(true, WgcTextureCapture::supported(), kind, window_method) == CaptureRoute::Textures) {
            schedule_gpu_retry("initial start failed");
        }
        const auto complete_preview = [&](PreviewReader& output,
                                          std::expected<std::optional<BgraVideoFrameView>, HRESULT> preview) {
            if (!preview) {
                LOG_WARNING() << "Screen capture: Direct3D 11 RGB preview failed; disabling the preview";
                output.reader.reset();
                output.failed = true;
            } else if (*preview) {
                publish_preview(output.mode, std::move(**preview));
            }
        };
        const auto queue_preview = [&](const D3d11FrameBuffer& frame, int64_t timestamp_us, bool fresh) {
            for (auto* output : {&local, &remote}) {
                const auto mode = output->mode;
                const auto& demand = output == &local ? local_preview_ : remote_preview_;
                if (output->failed || output->generation != demand.generation ||
                    !preview_due(mode, timestamp_us, fresh))
                    continue;

                using Mode = D3d11PreviewReader::Mode;
                const auto size = mode == PreviewMode::Remote    ? Mode::Remote
                                  : mode == PreviewMode::Bounded ? Mode::Bounded
                                                                 : Mode::FullResolution;
                if (!output->reader)
                    output->reader = std::make_unique<D3d11PreviewReader>(device);
                if (mode != PreviewMode::Remote && !gpu_preview_failed &&
                    choose_preview_route(mode, luid_value(device->luid), render_adapter_ ? render_adapter_() : 0) ==
                        PreviewRoute::Gpu) {
                    auto drawn = output->reader->draw(frame, timestamp_us, size);
                    if (drawn) {
                        if (*drawn)
                            publish_preview(mode, std::move(**drawn));
                        continue;
                    }
                    LOG_WARNING() << "Screen capture: Direct3D 11 GPU preview failed ("
                                  << std::format("0x{:08X}", static_cast<unsigned long>(drawn.error()))
                                  << "); reading the preview back to the CPU";
                    gpu_preview_failed = true;
                }
                complete_preview(*output, output->reader->poll(frame, timestamp_us, size));
            }
        };
        const std::function<void()> texture_probe = [&] {
            const auto now = CaptureHold::Clock::now();
            webrtc::scoped_refptr<D3d11FrameBuffer> frame;
            switch (textures->poll(frame)) {
                case WgcTextureCapture::Poll::Frame:
                    if (trace.enabled)
                        ++trace.frames;
                    gpu_first_frame_deadline.reset();
                    gpu_retry_attempts = 0;
                    last_gpu_frame_at = now;
                    if (frame->width() <= 1 && frame->height() <= 1) {
                        hold_.on_hidden();
                        return;
                    }
                    latest_native_frame = frame;
                    hold_.on_live(now);
                    {
                        const auto timestamp_us = webrtc::TimeMicros();
                        {
                            utils::ScopedDuration duration(trace.enabled ? &trace.submit : nullptr);
                            if (!submit_native(frame, timestamp_us) && trace.enabled)
                                ++trace.rejected;
                        }
                        queue_preview(*frame, timestamp_us, true);
                    }
                    return;
                case WgcTextureCapture::Poll::NoFrame:
                    if (trace.enabled)
                        ++trace.no_frame;
                    if (!latest_native_frame) {
                        if (gpu_first_frame_deadline && now >= *gpu_first_frame_deadline) {
                            LOG_WARNING() << "Screen capture: recovered WGC GPU capture produced no frame within "
                                             "timeout; returning to CPU";
                            textures.reset();
                            gpu_first_frame_deadline.reset();
                            last_gpu_frame_at.reset();
                            schedule_gpu_retry("no first frame");
                            return;
                        }
                        hold_.on_unavailable(now);
                        return;
                    }
                    hold_.on_live(now);
                    {
                        const auto timestamp_us = webrtc::TimeMicros();
                        queue_preview(*latest_native_frame, timestamp_us, false);
                        repeat_idle_frame(timestamp_us, latest_native_frame);
                    }
                    return;
                case WgcTextureCapture::Poll::Failed:
                    if (trace.enabled)
                        ++trace.failed;
                    textures.reset();
                    latest_native_frame = nullptr;
                    gpu_first_frame_deadline.reset();
                    last_gpu_frame_at.reset();
                    schedule_gpu_retry("poll failed");
                    return;
            }
            LOG_ERROR() << "texture_probe: no result";
        };
        const auto window = reinterpret_cast<HWND>(static_cast<intptr_t>(source_id));
        webrtc::DesktopSize window_size;
        std::optional<Clock::time_point> restart_at;
        const std::function<void()> cpu_probe = [&] {
            if (kind == DesktopCaptureKind::Window && callback.fallback == Fallback::Available) {
                // WebRTC can keep the old WGC surface or fail in Recreate on a resize.
                // Keep repeating the held frame until the window settles.
                RECT rect{};
                if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &rect, sizeof(rect)))) {
                    callback.fallback = Fallback::Requested;
                    return;
                }
                const webrtc::DesktopSize size(rect.right - rect.left, rect.bottom - rect.top);
                if (size.is_empty()) {
                    hold_.on_hidden();
                    return;
                }
                if (!size.equals(window_size)) {
                    if (!window_size.is_empty())
                        restart_at = Clock::now() + kCaptureIdleRepeatEvery;
                    window_size = size;
                }
                if (restart_at) {
                    if (Clock::now() < *restart_at) {
                        repeat_idle_frame(webrtc::TimeMicros());
                        return;
                    }
                    restart_at.reset();
                    auto replacement = start_cpu(WindowCaptureMethod::Wgc);
                    if (!replacement) {
                        callback.fallback = Fallback::Requested;
                        return;
                    }
                    capturer = std::move(replacement);
                }
            }
            capturer->CaptureFrame();
        };
        const std::function<bool(Clock::time_point)> wait_for_frame = [&](Clock::time_point wait_deadline) {
            if (should_wake_capture())
                return false;
            if (textures && waiter.ready()) {
                if (last_gpu_frame_at) {
                    const auto min_interval = std::chrono::microseconds(1'000'000 / std::max(max_fps, 1)) * 3 / 4;
                    const auto earliest = *last_gpu_frame_at + min_interval;
                    if (Clock::now() < earliest) {
                        wait_until(std::min(earliest, wait_deadline));
                        if (should_wake_capture())
                            return false;
                    }
                }
                {
                    std::scoped_lock lock(wake_mutex_);
                    if (should_wake_capture())
                        return false;
                    waiter.reset_signal();
                }
                return textures->wait_for_frame(wait_deadline - Clock::now(), waiter.wake_handle());
            }
            wait_until(wait_deadline);
            return false;
        };
        auto deadline = Clock::now();
        do {
            // Closing to the tray can leave the window handle alive.
            if (kind == DesktopCaptureKind::Window && (!IsWindow(window) || !IsWindowVisible(window))) {
                OnCaptureResult(webrtc::DesktopCapturer::Result::ERROR_PERMANENT, nullptr);
                break;
            }

            trace.on_tick(textures != nullptr, static_cast<int>(local_preview_.mode.load()));
            const bool hidden = kind == DesktopCaptureKind::Window && window_minimized_or_cloaked(window);
            const auto current_hardware = gpu_device_ ? gpu_device_(GpuDeviceRequest::Snapshot) : std::nullopt;
            const auto current_device = current_hardware ? current_hardware->d3d : nullptr;
            if (textures && !current_device) {
                LOG_INFO() << "Screen capture: hardware video encoding is off or lost; capturing on the CPU";
                textures.reset();
                latest_native_frame = nullptr;
                gpu_retry_at.reset();
                gpu_first_frame_deadline.reset();
                last_gpu_frame_at.reset();
                gpu_retry_attempts = 0;
            }
            if (!textures && current_device) {
                const bool fresh_device = current_device != device;
                const bool retry_due = !fresh_device && !hidden && gpu_retry_at && Clock::now() >= *gpu_retry_at &&
                                       gpu_retry_attempts <= kWgcGpuRetryMaxAttempts;
                if (fresh_device || retry_due) {
                    if (fresh_device) {
                        // Try each fresh hardware snapshot once. Existing frames and encoders
                        // retain the old device until their own work has finished.
                        device = current_device;
                        gpu_retry_at.reset();
                        gpu_retry_attempts = 0;
                    }
                    if (!dxgi_trace &&
                        choose_capture_route(true, WgcTextureCapture::supported(), kind, window_method) ==
                            CaptureRoute::Textures) {
                        auto started = WgcTextureCapture::start(device, kind, source_id, max_fps);
                        if (started) {
                            textures = std::move(*started);
                            capturer.reset();
                            latest_native_frame = nullptr;
                            local = {};
                            remote = {};
                            gpu_preview_failed = false;
                            gpu_retry_at.reset();
                            gpu_first_frame_deadline = Clock::now() + kWgcGpuFirstFrameTimeout;
                            last_gpu_frame_at.reset();
                            LOG_INFO() << "Screen capture: "
                                       << (fresh_device ? "hardware device recovered; " : "WGC GPU capture recovered; ")
                                       << "Windows Graphics Capture into Direct3D 11 textures on " << device->name;
                        } else if (fresh_device) {
                            LOG_WARNING()
                                << "Screen capture: recovered GPU capture is unavailable, " << started.error();
                        } else {
                            schedule_gpu_retry(started.error().c_str());
                        }
                    } else {
                        gpu_retry_at.reset();
                    }
                }
            }
            // NV12 drawing and asynchronous BGRA readback have separate staging
            // state. Switching the format on a single reader drops pending frames.
            const auto collect = [&](PreviewReader& output, const PreviewOutput& demand) {
                const auto generation = demand.generation.load();
                const auto mode = demand.mode.load();
                if (!textures || mode == PreviewMode::Disabled || hidden) {
                    output = {};
                } else if (output.generation != generation || output.mode != mode) {
                    output = {nullptr, generation, mode};
                } else if (output.reader) {
                    complete_preview(output, output.reader->collect());
                }
            };
            collect(local, local_preview_);
            collect(remote, remote_preview_);
            if (!textures && !capturer) {
                LOG_WARNING() << "Screen capture: Direct3D 11 textures failed; capturing on the CPU";
                capturer = cpu_capturer();
                if (!capturer) {
                    OnCaptureResult(webrtc::DesktopCapturer::Result::ERROR_PERMANENT, nullptr);
                    break;
                }
            }
            if (capturer && callback.fallback == Fallback::Requested) {
                LOG_WARNING() << "Windows Graphics Capture failed, trying GDI";
                capturer = start_cpu(WindowCaptureMethod::Gdi);
                if (!capturer) {
                    OnCaptureResult(webrtc::DesktopCapturer::Result::ERROR_PERMANENT, nullptr);
                    break;
                }
            }
            const bool running =
                capture_tick(textures ? texture_probe : cpu_probe, hidden, max_fps, deadline, wait_for_frame);
            trace.report(false);
            if (!running) {
                break;
            }
        } while (true);
    }

} // namespace driscord::media::detail

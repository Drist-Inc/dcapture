#include "media/video/screen/video_source.hpp"

#include "modules/desktop_capture/desktop_capture_options.h"
#include "modules/desktop_capture/desktop_frame.h"
#include "utils/log.hpp"

#if defined(WEBRTC_USE_PIPEWIRE)
#include "media/video/codecs/hardware_encoding.hpp"
#include "media/video/gpu/linux/cuda_dmabuf_converter.hpp"
#include "media/video/gpu/linux/cuda_frames.hpp"
#include "media/video/gpu/linux/ffmpeg_frames.hpp"
#include "media/video/screen/linux/pipewire_gpu_capture.hpp"

#include "libyuv/convert_argb.h"
#include "modules/desktop_capture/linux/wayland/base_capturer_pipewire.h"
#include "modules/desktop_capture/linux/wayland/egl_dmabuf.h"
#include "rtc_base/time_utils.h"
#include <glib.h>

#include <array>
#include <expected>
#endif
#if defined(WEBRTC_USE_X11)
#include "modules/desktop_capture/linux/x11/shared_x_display.h"
#include "modules/desktop_capture/linux/x11/x_error_trap.h"
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fstream>
#include <string>
#endif

namespace {
    using namespace driscord::media;
    using namespace driscord::media::detail;

#if defined(WEBRTC_USE_X11)
    bool window_hidden(int64_t window_id, const webrtc::scoped_refptr<webrtc::SharedXDisplay>& display) {
        if (!display)
            return false;
        XWindowAttributes attributes{};
        webrtc::XErrorTrap error_trap(display->display());
        const Status found = XGetWindowAttributes(display->display(), static_cast<::Window>(window_id), &attributes);
        return error_trap.GetLastErrorAndDisable() == 0 && found != 0 && attributes.map_state != IsViewable;
    }

    struct XResClientIdSpec {
        XID client;
        unsigned int mask;
    };

    struct XResClientIdValue {
        XResClientIdSpec spec;
        long length;
        void* value;
    };

    constexpr unsigned int kXResLocalClientPidMask = 1u << 1;

    struct LibXRes {
        Status (*query_client_ids)(Display*, long, XResClientIdSpec*, long*, XResClientIdValue**) = nullptr;
        pid_t (*client_pid)(XResClientIdValue*) = nullptr;
        void (*destroy_client_ids)(long, XResClientIdValue*) = nullptr;
    };

    const LibXRes& libxres() {
        static const LibXRes library = [] {
            void* handle = dlopen("libXRes.so.1", RTLD_NOW | RTLD_LOCAL);
            if (!handle)
                return LibXRes{};
            LibXRes loaded{
                .query_client_ids =
                    reinterpret_cast<decltype(LibXRes::query_client_ids)>(dlsym(handle, "XResQueryClientIds")),
                .client_pid = reinterpret_cast<decltype(LibXRes::client_pid)>(dlsym(handle, "XResGetClientPid")),
                .destroy_client_ids =
                    reinterpret_cast<decltype(LibXRes::destroy_client_ids)>(dlsym(handle, "XResClientIdsDestroy")),
            };
            if (loaded.query_client_ids && loaded.client_pid && loaded.destroy_client_ids)
                return loaded;
            dlclose(handle);
            return LibXRes{};
        }();
        return library;
    }

    pid_t client_process(Display* display, ::Window window) {
        const auto& xres = libxres();
        if (!xres.query_client_ids)
            return 0;

        XResClientIdSpec spec{
            .client = window,
            .mask = kXResLocalClientPidMask,
        };
        long count = 0;
        XResClientIdValue* ids = nullptr;
        webrtc::XErrorTrap error_trap(display);
        const Status status = xres.query_client_ids(display, 1, &spec, &count, &ids);
        pid_t process = 0;
        if (error_trap.GetLastErrorAndDisable() == 0 && status == Success) {
            for (long i = 0; i < count && process <= 0; ++i) process = xres.client_pid(&ids[i]);
        }
        if (ids)
            xres.destroy_client_ids(count, ids);
        return process > 0 ? process : 0;
    }

    pid_t declared_process(Display* display, ::Window window) {
        webrtc::XErrorTrap error_trap(display);
        Atom type = None;
        int format = 0;
        unsigned long count = 0;
        unsigned long remaining = 0;
        unsigned char* data = nullptr;
        const int status = XGetWindowProperty(display,
                                              window,
                                              XInternAtom(display, "_NET_WM_PID", True),
                                              0,
                                              1,
                                              False,
                                              XA_CARDINAL,
                                              &type,
                                              &format,
                                              &count,
                                              &remaining,
                                              &data);
        pid_t process = 0;
        if (error_trap.GetLastErrorAndDisable() == 0 && status == Success && data && format == 32 && count == 1)
            process = static_cast<pid_t>(*reinterpret_cast<const unsigned long*>(data));
        if (data)
            XFree(data);
        return process;
    }

    bool user_process(pid_t pid) {
        if (pid <= 1)
            return false;
        const std::string path = "/proc/" + std::to_string(pid);
        struct stat info{};
        if (stat(path.c_str(), &info) != 0 || info.st_uid != getuid())
            return false;
        std::ifstream command(path + "/cmdline");
        return command.peek() != std::ifstream::traits_type::eof();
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

    class DmaBufRegistration final {
    public:
        DmaBufRegistration() = default;

        ~DmaBufRegistration() {
            if (stream_)
                stream_->SetDmaBufConsumer(nullptr);
        }

        DmaBufRegistration(const DmaBufRegistration&) = delete;
        DmaBufRegistration& operator=(const DmaBufRegistration&) = delete;

        void attach(webrtc::scoped_refptr<webrtc::SharedScreenCastStream> stream,
                    webrtc::SharedScreenCastStream::DmaBufConsumer* consumer) {
            stream_ = std::move(stream);
            if (stream_)
                stream_->SetDmaBufConsumer(consumer);
        }

    private:
        webrtc::scoped_refptr<webrtc::SharedScreenCastStream> stream_;
    };

    std::unique_ptr<webrtc::DesktopCapturer> portal_capturer(DmaBufRegistration& registration,
                                                             webrtc::SharedScreenCastStream::DmaBufConsumer* consumer,
                                                             int64_t adapter) {
        auto options = webrtc::DesktopCaptureOptions::CreateDefault();
        options.set_allow_pipewire(true);
        options.set_prefer_cursor_embedded(true);
        // A Mesa Wayland display can lack the modifiers of the NVIDIA output.
        if (auto egl = webrtc::EglDmaBuf::CreateDefault()) {
            auto id = static_cast<dev_t>(adapter);
            if (!id) {
                const auto devices = egl->GetDevices();
                if (devices.size() == 1)
                    id = devices.front();
            }
            if (id) {
                auto* device = egl->GetRenderDevice(id);
                if (device && device->EnsureInitialized() && egl->SetPreferredRenderDevice(id))
                    LOG_INFO() << "Screen capture: PipeWire DRM device " << id;
                else
                    LOG_WARNING() << "Screen capture: DRM device " << id << " unavailable, using default EGL display";
            }
            options.set_screencast_stream(webrtc::SharedScreenCastStream::CreateWithEglDmaBuf(std::move(egl)));
        }
        registration.attach(options.screencast_stream(), consumer);
        return webrtc::DesktopCapturer::CreateGenericCapturer(options);
    }

    std::expected<std::unique_ptr<DmaBufConverter>, std::string>
    cuda_converter(const std::shared_ptr<const CudaDriver>& driver, int ordinal) {
        if (!driver)
            return std::unexpected("the CUDA driver is unavailable");
        return create_cuda_dmabuf_converter(driver, ordinal);
    }
#endif

    class CaptureCallback final : public webrtc::DesktopCapturer::Callback {
    public:
        CaptureCallback(webrtc::DesktopCapturer::Callback& source,
                        const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& latest_native)
            : source_(source)
            , latest_native_(latest_native) {}

        void OnCaptureResult(webrtc::DesktopCapturer::Result result,
                             std::unique_ptr<webrtc::DesktopFrame> frame) override {
            if (result == webrtc::DesktopCapturer::Result::ERROR_TEMPORARY && latest_native_)
                return;
            source_.OnCaptureResult(result, std::move(frame));
        }

    private:
        webrtc::DesktopCapturer::Callback& source_;
        const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& latest_native_;
    };
} // namespace

namespace driscord::media::detail {
    using Clock = utils::MetricsClock;

    void DesktopVideoSource::wait_until(Clock::time_point deadline) { wait_until_cv(deadline); }

    bool DesktopVideoSource::portal_available() {
#if defined(WEBRTC_USE_PIPEWIRE)
        return webrtc::BaseCapturerPipeWire::IsSupported();
#else
        return false;
#endif
    }

    std::optional<uint32_t> DesktopVideoSource::window_process([[maybe_unused]] int64_t window_id) {
#if defined(WEBRTC_USE_X11)
        const auto display = webrtc::SharedXDisplay::CreateDefault();
        if (!display)
            return std::nullopt;
        const auto window = static_cast<::Window>(window_id);
        pid_t process = client_process(display->display(), window);
        if (process == 0)
            process = declared_process(display->display(), window);
        if (!user_process(process))
            return std::nullopt;
        return static_cast<uint32_t>(process);
#else
        return std::nullopt;
#endif
    }

    std::unique_ptr<webrtc::DesktopCapturer>
    DesktopVideoSource::make_capturer(DesktopCaptureKind kind, [[maybe_unused]] WindowCaptureMethod window_method) {
        auto options = webrtc::DesktopCaptureOptions::CreateDefault();
        switch (kind) {
            case DesktopCaptureKind::Screen:
                options.set_use_update_notifications(true);
                return webrtc::DesktopCapturer::CreateScreenCapturer(options);
            case DesktopCaptureKind::Window:
                return webrtc::DesktopCapturer::CreateWindowCapturer(options);
            case DesktopCaptureKind::Portal: {
#if defined(WEBRTC_USE_PIPEWIRE)
                options.set_allow_pipewire(true);
                return webrtc::DesktopCapturer::CreateGenericCapturer(options);
#else
                return nullptr;
#endif
            }
        }
        LOG_ERROR() << "Desktop capture: unknown kind " << static_cast<int>(kind);
        return nullptr;
    }

    void DesktopVideoSource::run_capture(DesktopCaptureKind kind,
                                         webrtc::DesktopCapturer::SourceId source_id,
                                         int max_fps,
                                         WindowCaptureMethod window_method,
                                         const std::function<void(bool)>& ready) {
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> latest_native_frame;
        CaptureCallback callback(*this, latest_native_frame);
        std::function<bool(Clock::time_point)> wait_for_frame;
#if defined(WEBRTC_USE_PIPEWIRE)
        CaptureThreadContext context;
        const auto nvenc_device = [this](GpuDeviceRequest request) -> std::optional<HardwareDevice> {
            auto device = gpu_device_ ? gpu_device_(request) : std::nullopt;
            if (device && device->backend != HardwareBackend::Nvenc)
                return std::nullopt;
            return device;
        };
        std::shared_ptr<PipeWireGpuCapture> gpu;
        struct WakeGuard {
            DesktopVideoSource& source;
            ~WakeGuard() { source.set_wake_handler({}); }
        } wake_guard{*this};
        int64_t gpu_adapter = 0;
        const auto request_thumbnail = [&] {
            constexpr auto tolerance_us =
                std::chrono::duration_cast<std::chrono::microseconds>(kRemotePreviewJitterTolerance).count();
            const auto generation = remote_preview_.mode == PreviewMode::Remote ? remote_preview_.generation.load() : 0;
            gpu->request_thumbnail(generation, remote_preview_.deadline_us.value_or(0) - tolerance_us);
            return generation;
        };
        uint64_t requested = 0;
        if (const auto device =
                kind == DesktopCaptureKind::Portal ? nvenc_device(GpuDeviceRequest::Probe) : std::nullopt) {
            const auto driver = load_cuda_driver();
            auto converter = cuda_converter(driver, device->device.ordinal);
            if (converter) {
                FrameSize max_size;
                {
                    std::scoped_lock lock(mutex_);
                    max_size = {frame_.max_resolution.first, frame_.max_resolution.second};
                }
                gpu = std::make_shared<PipeWireGpuCapture>(std::move(*converter), max_size, max_fps);
                requested = request_thumbnail();
                const std::weak_ptr<PipeWireGpuCapture> wake_gpu = gpu;
                set_wake_handler([wake_gpu] {
                    if (auto active = wake_gpu.lock())
                        active->wake();
                });
                wait_for_frame = [&](auto deadline) {
                    if (should_wake_capture())
                        return false;
                    if (gpu->active())
                        return gpu->wait_until(deadline);
                    wait_until(deadline);
                    return false;
                };
                const auto node = cuda_render_node(*driver, device->device.ordinal);
                gpu_adapter = node ? device_number(*node) : 0;
                LOG_INFO() << "Screen capture: PipeWire DMA-BUF into CUDA NV12 on " << device->name;
            } else {
                LOG_INFO() << "Screen capture: CPU path, " << converter.error();
            }
        }
        DmaBufRegistration registration;
        auto capturer = kind == DesktopCaptureKind::Portal ? portal_capturer(registration, gpu.get(), gpu_adapter)
                                                           : make_capturer(kind, window_method);
#else
        auto capturer = make_capturer(kind, window_method);
#endif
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
#if defined(WEBRTC_USE_PIPEWIRE)
        {
            std::scoped_lock lock(mutex_);
            const std::weak_ptr<PipeWireGpuCapture> capture = gpu;
            capture_diagnostics_ = [capture]() -> std::optional<CaptureMetrics> {
                if (auto active = capture.lock())
                    return active->diagnostic_metrics();
                return std::nullopt;
            };
            capture_metrics_ = [capture](bool begin) -> std::optional<CaptureMetrics> {
                if (auto active = capture.lock()) {
                    if (begin) {
                        active->begin_metrics();
                        return std::nullopt;
                    }

                    return active->finish_metrics();
                }

                return std::nullopt;
            };
        }
#endif
        capturer->SetMaxFrameRate(static_cast<uint32_t>(max_fps));
        capturer->Start(&callback);
        ready(true);
#if defined(WEBRTC_USE_X11)
        const auto display = kind == DesktopCaptureKind::Window ? webrtc::SharedXDisplay::CreateDefault() : nullptr;
        bool cached_hidden = false;
        std::optional<Clock::time_point> last_hidden_check;
#endif
#if defined(WEBRTC_USE_PIPEWIRE)
        const auto cpu_preview =
            [&](PreviewMode mode, const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame, int64_t timestamp_us) {
                const auto size = preview_size(mode, frame->width(), frame->height());
                if (size.width <= 1 || size.height <= 1)
                    return;
                const auto scaled = frame->Scale(size.width, size.height);
                auto types = std::array{webrtc::VideoFrameBuffer::Type::kNV12};
                const auto mapped = scaled && scaled->type() == webrtc::VideoFrameBuffer::Type::kNative
                                        ? scaled->GetMappedFrameBuffer(types)
                                        : scaled;
                if (!mapped || mapped->type() != webrtc::VideoFrameBuffer::Type::kNV12)
                    return;
                const auto* nv12 = mapped->GetNV12();
                const int row_bytes = nv12->width() * 4;
                auto pixels = acquire_preview_pixels(static_cast<size_t>(row_bytes) * nv12->height());
                if (libyuv::NV12ToARGBMatrix(nv12->DataY(),
                                             nv12->StrideY(),
                                             nv12->DataUV(),
                                             nv12->StrideUV(),
                                             pixels->data(),
                                             row_bytes,
                                             &libyuv::kYuvH709Constants,
                                             nv12->width(),
                                             nv12->height()) != 0)
                    return;
                publish_preview(mode,
                                BgraVideoFrameView{
                                    .data = pixels->data(),
                                    .stride = row_bytes,
                                    .width = nv12->width(),
                                    .height = nv12->height(),
                                    .timestamp_us = timestamp_us,
                                    .keep_alive = pixels,
                                });
            };
        const auto preview =
            [&](const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame, int64_t timestamp_us, bool fresh) {
                const auto local = local_preview_.mode.load();
                if (preview_due(local, timestamp_us, fresh)) {
                    const auto* cuda = CudaFrameBuffer::from(*frame);
                    if (cuda && choose_preview_route(local, gpu_adapter, render_adapter_ ? render_adapter_() : 0) ==
                                    PreviewRoute::Gpu)
                        publish_preview(local, cuda->gpu_view(timestamp_us));
                    else
                        cpu_preview(local, frame, timestamp_us);
                }
            };
        // An empty poll can mean the next DMA-BUF is still being converted.
        std::optional<int64_t> idle_since_us;
        const auto poll_gpu = [&] {
            webrtc::scoped_refptr<webrtc::VideoFrameBuffer> frame;
            std::optional<PipeWireGpuCapture::Thumbnail> thumbnail;
            const auto polled = gpu->poll(frame, &thumbnail);
            switch (polled) {
                case PipeWireGpuCapture::Poll::Frame: {
                    const auto timestamp_us = webrtc::TimeMicros();
                    latest_native_frame = frame;
                    hold_.on_live(CaptureHold::Clock::now());
                    (void) submit_native(frame, timestamp_us);
                    preview(frame, timestamp_us, true);
                    idle_since_us.reset();
                    if (remote_preview_.mode == PreviewMode::Remote)
                        remote_preview_.pending_us = timestamp_us;
                    if (thumbnail && requested == remote_preview_.generation &&
                        preview_due(PreviewMode::Remote, timestamp_us, true)) {
                        if (thumbnail->pixels.data) {
                            thumbnail->pixels.timestamp_us = timestamp_us;
                            publish_preview(PreviewMode::Remote, std::move(thumbnail->pixels));
                            if (thumbnail->superseded)
                                remote_preview_.pending_us = timestamp_us;
                        } else {
                            cpu_preview(PreviewMode::Remote, frame, timestamp_us);
                        }
                    }
                    requested = request_thumbnail();
                    return;
                }
                case PipeWireGpuCapture::Poll::NoFrame: {
                    if (!latest_native_frame) {
                        requested = request_thumbnail();
                        return;
                    }
                    const auto timestamp_us = webrtc::TimeMicros();
                    hold_.on_live(CaptureHold::Clock::now());
                    preview(latest_native_frame, timestamp_us, false);
                    if (!idle_since_us)
                        idle_since_us = timestamp_us;
                    if (timestamp_us - *idle_since_us >= 1'000'000 / max_fps &&
                        preview_due(PreviewMode::Remote, timestamp_us, false))
                        cpu_preview(PreviewMode::Remote, latest_native_frame, timestamp_us);
                    requested = request_thumbnail();
                    repeat_idle_frame(timestamp_us, latest_native_frame);
                    return;
                }
                case PipeWireGpuCapture::Poll::Failed:
                    LOG_WARNING() << "Screen capture: PipeWire DMA-BUF capture failed; capturing on the CPU";
                    latest_native_frame = nullptr;
                    return;
            }
            LOG_ERROR() << "Screen capture: invalid PipeWire poll result " << static_cast<int>(polled);
        };
#endif
        const std::function<void()> probe = [&] {
            capturer->CaptureFrame();
#if defined(WEBRTC_USE_PIPEWIRE)
            if (gpu)
                poll_gpu();
#endif
        };
        auto deadline = Clock::now();
        do {
#if defined(WEBRTC_USE_PIPEWIRE)
            context.dispatch_pending();
            if (gpu && gpu->active() && !nvenc_device(GpuDeviceRequest::Snapshot)) {
                LOG_INFO() << "Screen capture: hardware video encoding is off or lost; capturing on the CPU";
                gpu->disable();
                latest_native_frame = nullptr;
            }
#endif
            bool hidden = false;
#if defined(WEBRTC_USE_X11)
            if (kind == DesktopCaptureKind::Window && display) {
                const auto check_now = Clock::now();
                if (cached_hidden || !last_hidden_check ||
                    check_now - *last_hidden_check >= kCaptureWindowCheckInterval) {
                    cached_hidden = window_hidden(source_id, display);
                    last_hidden_check = check_now;
                }
                hidden = cached_hidden;
            }
#endif
            if (!capture_tick(probe, hidden, max_fps, deadline, wait_for_frame)) {
                break;
            }
        } while (true);
#if defined(WEBRTC_USE_PIPEWIRE)
        const auto final_gpu_metrics = gpu ? std::optional(gpu->diagnostic_metrics()) : std::nullopt;
        {
            std::scoped_lock lock(mutex_);
            capture_metrics_ = {};
            capture_diagnostics_ = [final_gpu_metrics] { return final_gpu_metrics; };
        }
#endif
    }

} // namespace driscord::media::detail

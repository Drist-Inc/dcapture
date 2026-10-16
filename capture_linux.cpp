#include "media/video/screen/video_source.hpp"

#include "modules/desktop_capture/desktop_capture_options.h"
#include "modules/desktop_capture/desktop_frame.h"
#include "utils/log.hpp"

#if defined(WEBRTC_USE_PIPEWIRE)
#include "media/video/codecs/hardware_encoding.hpp"
#include "media/video/gpu/cuda_dmabuf_converter_linux.hpp"
#include "media/video/gpu/cuda_frames_linux.hpp"
#include "media/video/gpu/ffmpeg_frames_linux.hpp"
#include "media/video/screen/pipewire_gpu_capture_linux.hpp"

#include "libyuv/convert_argb.h"
#include "modules/desktop_capture/linux/wayland/base_capturer_pipewire.h"
#include "rtc_base/time_utils.h"
#include <glib.h>

#include <array>
#include <expected>
#endif
#if defined(WEBRTC_USE_X11)
#include "modules/desktop_capture/linux/x11/shared_x_display.h"
#include "modules/desktop_capture/linux/x11/x_error_trap.h"
#include <X11/Xlib.h>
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
                                                             webrtc::SharedScreenCastStream::DmaBufConsumer* consumer) {
        auto options = webrtc::DesktopCaptureOptions::CreateDefault();
        options.set_allow_pipewire(true);
        options.set_prefer_cursor_embedded(true);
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
            case DesktopCaptureKind::Portal: {
#if defined(WEBRTC_USE_PIPEWIRE)
                DmaBufRegistration registration;
                return portal_capturer(registration, nullptr);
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
#if defined(WEBRTC_USE_PIPEWIRE)
        CaptureThreadContext context;
        const auto nvenc_device = [this]() -> std::optional<HardwareDevice> {
            auto device = gpu_device_ ? gpu_device_() : std::nullopt;
            if (device && device->backend != HardwareBackend::Nvenc)
                return std::nullopt;
            return device;
        };
        std::unique_ptr<PipeWireGpuCapture> gpu;
        int64_t gpu_adapter = 0;
        if (const auto device = kind == DesktopCaptureKind::Portal ? nvenc_device() : std::nullopt) {
            const auto driver = load_cuda_driver();
            auto converter = cuda_converter(driver, device->device.ordinal);
            if (converter) {
                FrameSize max_size;
                {
                    std::scoped_lock lock(mutex_);
                    max_size = {max_resolution_.first, max_resolution_.second};
                }
                gpu = std::make_unique<PipeWireGpuCapture>(std::move(*converter), max_size);
                const auto node = cuda_render_node(*driver, device->device.ordinal);
                gpu_adapter = node ? device_number(*node) : 0;
                LOG_INFO() << "Screen capture: PipeWire DMA-BUF into CUDA NV12 on " << device->name;
            } else {
                LOG_INFO() << "Screen capture: CPU path, " << converter.error();
            }
        }
        DmaBufRegistration registration;
        auto capturer = kind == DesktopCaptureKind::Portal ? portal_capturer(registration, gpu.get())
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
        capturer->SetMaxFrameRate(static_cast<uint32_t>(max_fps));
        capturer->Start(&callback);
        ready(true);
#if defined(WEBRTC_USE_X11)
        const auto display = kind == DesktopCaptureKind::Window ? webrtc::SharedXDisplay::CreateDefault() : nullptr;
#endif
#if defined(WEBRTC_USE_PIPEWIRE)
        uint64_t previewed_generation = preview_refresh_generation_;
        const auto cpu_preview = [&](const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame,
                                     int64_t timestamp_us) {
            const auto size = preview_size(frame->width(), frame->height());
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
            publish_preview(BgraVideoFrameView{.data = pixels->data(),
                                               .stride = row_bytes,
                                               .width = nv12->width(),
                                               .height = nv12->height(),
                                               .timestamp_us = timestamp_us,
                                               .keep_alive = pixels});
        };
        const auto preview = [&](const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame, int64_t timestamp_us) {
            const uint64_t generation = preview_refresh_generation_;
            if (!preview_due(timestamp_us))
                return;
            previewed_generation = generation;
            const auto* cuda = CudaFrameBuffer::from(*frame);
            const auto route =
                cuda ? choose_preview_route(preview_mode_.load(), gpu_adapter, render_adapter_ ? render_adapter_() : 0)
                     : PreviewRoute::Cpu;
            switch (route) {
                case PreviewRoute::Gpu:
                    publish_preview(cuda->gpu_view(timestamp_us));
                    return;
                case PreviewRoute::Cpu:
                    cpu_preview(frame, timestamp_us);
                    return;
            }
            LOG_ERROR() << "Screen capture: invalid preview route " << static_cast<int>(route);
        };
        const auto poll_gpu = [&] {
            webrtc::scoped_refptr<webrtc::VideoFrameBuffer> frame;
            const auto polled = gpu->poll(frame);
            switch (polled) {
                case PipeWireGpuCapture::Poll::Frame: {
                    const auto timestamp_us = webrtc::TimeMicros();
                    latest_native_frame = frame;
                    hold_.on_live(CaptureHold::Clock::now());
                    (void) submit_native(frame, timestamp_us);
                    preview(frame, timestamp_us);
                    return;
                }
                case PipeWireGpuCapture::Poll::NoFrame: {
                    if (!latest_native_frame)
                        return;
                    const auto timestamp_us = webrtc::TimeMicros();
                    hold_.on_live(CaptureHold::Clock::now());
                    if (previewed_generation != preview_refresh_generation_)
                        preview(latest_native_frame, timestamp_us);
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
        auto deadline = std::chrono::steady_clock::now();
        do {
#if defined(WEBRTC_USE_PIPEWIRE)
            context.dispatch_pending();
            if (gpu && gpu->active() && !nvenc_device()) {
                LOG_INFO() << "Screen capture: hardware video encoding is off or lost; capturing on the CPU";
                gpu->disable();
                latest_native_frame = nullptr;
            }
#endif
            bool hidden = false;
#if defined(WEBRTC_USE_X11)
            hidden = kind == DesktopCaptureKind::Window && window_hidden(source_id, display);
#endif
            if (!capture_tick(probe, hidden, max_fps, deadline)) {
                break;
            }
        } while (true);
    }

} // namespace driscord::media::detail

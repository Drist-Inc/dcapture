#include "media/video/screen/capture.hpp"

#include "media/runtime.hpp"
#include "media/runtime_internal.hpp"
#include "media/video/codecs/hardware_encoding.hpp"
#include "media/video/screen/video_source.hpp"

#include "api/make_ref_counted.h"
#include "api/scoped_refptr.h"

#include <memory>
#include <sstream>
#include <utility>

namespace driscord::media {

    struct ScreenCapture::Impl final {
        Impl(std::shared_ptr<WebRtcRuntime::Impl> runtime_value,
             ScreenCaptureCallbacks callbacks_value,
             int injected_max_fps);
        ~Impl();

        Impl(const Impl&) = delete;
        Impl& operator=(const Impl&) = delete;

        const std::shared_ptr<WebRtcRuntime::Impl> runtime;
        const ScreenCaptureCallbacks callbacks;
        const webrtc::scoped_refptr<detail::DesktopVideoSource> source;
    };

    ScreenCapture::Impl::Impl(std::shared_ptr<WebRtcRuntime::Impl> runtime_value,
                              ScreenCaptureCallbacks callbacks_value,
                              int injected_max_fps)
        : runtime(std::move(runtime_value))
        , callbacks(std::move(callbacks_value))
        , source(webrtc::make_ref_counted<detail::DesktopVideoSource>(
              callbacks.on_error,
              callbacks.on_ended,
              callbacks.on_paused,
              callbacks.on_preview,
              [hardware = runtime->hardware_video](
                  detail::DesktopVideoSource::GpuDeviceRequest request) -> std::optional<detail::HardwareDevice> {
                  if (!hardware)
                      return std::nullopt;
                  return request == detail::DesktopVideoSource::GpuDeviceRequest::Probe ? hardware->device()
                                                                                        : hardware->device_snapshot();
              },
              [hardware = runtime->hardware_video] { return hardware ? hardware->render_adapter() : int64_t{0}; },
              injected_max_fps)) {}

    ScreenCapture::Impl::~Impl() { source->stop_capture(); }

    ScreenCapture::ScreenCapture(WebRtcRuntime& runtime, ScreenCaptureCallbacks callbacks, int injected_max_fps)
        : impl_(std::make_shared<Impl>(runtime.impl_, std::move(callbacks), injected_max_fps)) {
        std::ostringstream context;
        context << "capture_owner=" << this;
        impl_->source->set_diagnostic_context(context.str());
    }

    ScreenCapture::~ScreenCapture() = default;

    bool ScreenCapture::start(DesktopCaptureKind kind,
                              int64_t source_id,
                              int max_fps,
                              int max_width,
                              int max_height,
                              WindowCaptureMethod window_method) {
        return impl_->source->start_capture(kind, source_id, max_fps, max_width, max_height, window_method);
    }

    void ScreenCapture::stop() noexcept { impl_->source->stop_capture(); }

    bool ScreenCapture::failed() const noexcept { return impl_->source->capture_failed(); }

    bool ScreenCapture::paused() const noexcept { return impl_->source->capture_paused(); }

    bool ScreenCapture::submit_bgra_frame(std::span<const uint8_t> bgra,
                                          int width,
                                          int height,
                                          int stride,
                                          int64_t timestamp_us) {
        return impl_->source->submit_bgra(bgra, width, height, stride, timestamp_us);
    }

    void ScreenCapture::set_preview_enabled(bool enabled, bool full_resolution) {
        impl_->source->set_preview_enabled(enabled, full_resolution);
    }

    void ScreenCapture::set_local_preview_fps(int fps) { impl_->source->set_local_preview_fps(fps); }

    void ScreenCapture::set_remote_preview_enabled(bool enabled) { impl_->source->set_remote_preview_enabled(enabled); }

    bool ScreenCapture::portal_available() { return detail::DesktopVideoSource::portal_available(); }

    std::vector<DesktopCaptureSource> ScreenCapture::sources(DesktopCaptureKind kind) {
        return detail::DesktopVideoSource::sources(kind);
    }

    std::optional<uint32_t> ScreenCapture::window_process(int64_t window_id) {
        return detail::DesktopVideoSource::window_process(window_id);
    }

    DesktopCaptureThumbnail
    ScreenCapture::thumbnail(DesktopCaptureKind kind, int64_t source_id, int max_width, int max_height) {
        return detail::DesktopVideoSource::grab_thumbnail(kind, source_id, max_width, max_height);
    }

    detail::DesktopVideoSource* ScreenCapture::shared_source() const noexcept { return impl_->source.get(); }

    std::string_view window_capture_method_name(WindowCaptureMethod method) {
        switch (method) {
            case WindowCaptureMethod::Wgc:
                return "wgc";
            case WindowCaptureMethod::Gdi:
                return "gdi";
        }
        LOG_ERROR() << "Window capture: unknown method " << static_cast<int>(method);
        return window_capture_method_name(kDefaultWindowCaptureMethod);
    }

    std::optional<WindowCaptureMethod> parse_window_capture_method(std::string_view name) {
        for (const auto method : {WindowCaptureMethod::Wgc, WindowCaptureMethod::Gdi}) {
            if (name == window_capture_method_name(method)) {
                return method;
            }
        }
        return std::nullopt;
    }
} // namespace driscord::media

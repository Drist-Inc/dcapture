#include "media/video/screen/capture.hpp"

#include "media/runtime.hpp"
#include "media/runtime_internal.hpp"
#include "media/video/codecs/hardware_encoding.hpp"
#include "media/video/screen/video_source.hpp"
#include "media/video/sinks.hpp"

#include "api/make_ref_counted.h"
#include "api/media_stream_interface.h"
#include "api/scoped_refptr.h"
#include "api/video_track_source_proxy_factory.h"

#include <memory>
#include <mutex>
#include <utility>

namespace driscord::media {

    struct ScreenCapture::Impl final {
        Impl(std::shared_ptr<WebRtcRuntime::Impl> runtime_value, ScreenCaptureCallbacks callbacks_value);
        ~Impl();

        Impl(const Impl&) = delete;
        Impl& operator=(const Impl&) = delete;

        webrtc::scoped_refptr<webrtc::VideoTrackInterface> preview_track_locked();

        const std::shared_ptr<WebRtcRuntime::Impl> runtime;
        const ScreenCaptureCallbacks callbacks;
        const webrtc::scoped_refptr<detail::DesktopVideoSource> source;
        std::mutex mutex;
        webrtc::scoped_refptr<webrtc::VideoTrackInterface> preview_track;
        detail::LocalVideoSink preview_sink;
    };

    ScreenCapture::Impl::Impl(std::shared_ptr<WebRtcRuntime::Impl> runtime_value,
                              ScreenCaptureCallbacks callbacks_value)
        : runtime(std::move(runtime_value))
        , callbacks(std::move(callbacks_value))
        , source(webrtc::make_ref_counted<detail::DesktopVideoSource>(
              callbacks.on_error,
              callbacks.on_ended,
              callbacks.on_paused,
              [hardware = runtime->hardware_video]() -> std::shared_ptr<detail::D3dDevice> {
                  const auto found = hardware ? hardware->device() : std::nullopt;
                  return found ? found->d3d : nullptr;
              }))
        , preview_sink(callbacks.on_preview) {}

    ScreenCapture::Impl::~Impl() {
        preview_sink.clear();
        source->stop_capture();
    }

    webrtc::scoped_refptr<webrtc::VideoTrackInterface> ScreenCapture::Impl::preview_track_locked() {
        if (!preview_track) {
            auto proxied = webrtc::CreateVideoTrackSourceProxy(runtime->signaling_thread.get(),
                                                               runtime->worker_thread.get(),
                                                               source.get());
            preview_track = runtime->factory->CreateVideoTrack(proxied, "driscord-screen-preview");
        }
        return preview_track;
    }

    ScreenCapture::ScreenCapture(WebRtcRuntime& runtime, ScreenCaptureCallbacks callbacks)
        : impl_(std::make_shared<Impl>(runtime.impl_, std::move(callbacks))) {}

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

    void ScreenCapture::set_preview_enabled(bool enabled) {
        if (!impl_->callbacks.on_preview) {
            return;
        }
        webrtc::scoped_refptr<webrtc::VideoTrackInterface> track;
        {
            std::scoped_lock lock(impl_->mutex);
            track = enabled ? impl_->preview_track_locked() : nullptr;
        }
        if (track) {
            (void) impl_->preview_sink.attach(std::move(track));
        } else {
            impl_->preview_sink.clear();
        }
    }

    bool ScreenCapture::portal_available() { return detail::DesktopVideoSource::portal_available(); }

    std::vector<DesktopCaptureSource> ScreenCapture::sources(DesktopCaptureKind kind) {
        return detail::DesktopVideoSource::sources(kind);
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

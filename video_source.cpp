#include "media/video/screen/video_source.hpp"

#include "media/video/screen/window_visibility.hpp"

#include "utils/log.hpp"

#include "api/video/i420_buffer.h"
#include "api/video/video_frame.h"
#include "libyuv/convert_argb.h"
#include "libyuv/convert_from_argb.h"
#include "libyuv/scale_argb.h"
#include "modules/desktop_capture/desktop_capture_options.h"
#include "modules/desktop_capture/desktop_frame.h"
#include "rtc_base/time_utils.h"

#if defined(WEBRTC_USE_PIPEWIRE)
#include "modules/desktop_capture/linux/wayland/base_capturer_pipewire.h"

#include <glib.h>
#elif defined(WEBRTC_WIN)
#include <objbase.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <future>
#include <limits>
#include <utility>

namespace driscord::media::detail {
namespace {

    struct FrameSize {
        int width = 0;
        int height = 0;
    };

    // Largest size with the source's aspect ratio that fits the bounds;
    // never upscales.
    FrameSize fit_within(int width, int height, int max_width, int max_height)
    {
        const double scale = std::min({ 1.0,
            static_cast<double>(max_width) / static_cast<double>(width),
            static_cast<double>(max_height) / static_cast<double>(height) });
        return {
            .width = std::max(1,
                static_cast<int>(std::floor(static_cast<double>(width) * scale))),
            .height = std::max(1,
                static_cast<int>(std::floor(static_cast<double>(height) * scale))),
        };
    }

    std::optional<webrtc::DesktopCapturer::SourceId> to_native_source_id(
        int64_t source_id)
    {
        const auto native_id
            = static_cast<webrtc::DesktopCapturer::SourceId>(source_id);
        if (static_cast<int64_t>(native_id) != source_id) {
            return std::nullopt;
        }
        return native_id;
    }

#if defined(WEBRTC_USE_PIPEWIRE)
    // The portal answers through GDBus, which dispatches async results and
    // signals on the thread-default GMainContext of the thread that made the
    // call. The capture thread owns one and pumps it between frames, so the
    // portal depends on neither Qt's GLib dispatcher nor another thread.
    class CaptureThreadContext final {
    public:
        CaptureThreadContext()
            : context_(g_main_context_new())
        {
            g_main_context_push_thread_default(context_);
        }

        // Declared before the capturer, so this runs after it is gone: the
        // calls it cancelled still complete here and release what they hold.
        ~CaptureThreadContext()
        {
            dispatch_pending();
            g_main_context_pop_thread_default(context_);
            g_main_context_unref(context_);
        }

        CaptureThreadContext(const CaptureThreadContext&) = delete;
        CaptureThreadContext& operator=(const CaptureThreadContext&) = delete;

        void dispatch_pending() noexcept
        {
            while (g_main_context_iteration(context_, FALSE)) {
            }
        }

    private:
        GMainContext* context_;
    };
#elif defined(WEBRTC_WIN)
    // Windows Graphics Capture wants COM on the thread that captures; like
    // the GLib context above, this outlives the capturer.
    class CaptureThreadContext final {
    public:
        CaptureThreadContext()
            : initialized_(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
        {
        }

        ~CaptureThreadContext()
        {
            if (initialized_) {
                CoUninitialize();
            }
        }

        CaptureThreadContext(const CaptureThreadContext&) = delete;
        CaptureThreadContext& operator=(const CaptureThreadContext&) = delete;

        void dispatch_pending() noexcept { }

    private:
        bool initialized_;
    };
#else
    struct CaptureThreadContext {
        void dispatch_pending() noexcept { }
    };
#endif

}

DesktopVideoSource::DesktopVideoSource(ErrorCallback on_error,
    EndedCallback on_capture_ended,
    PausedCallback on_capture_paused)
    : webrtc::AdaptedVideoTrackSource(2)
    , on_error_(std::move(on_error))
    , on_capture_ended_(std::move(on_capture_ended))
    , on_capture_paused_(std::move(on_capture_paused))
{
}

DesktopVideoSource::~DesktopVideoSource()
{
    stop_capture();
}

webrtc::MediaSourceInterface::SourceState DesktopVideoSource::state() const
{
    return webrtc::MediaSourceInterface::kLive;
}

bool DesktopVideoSource::remote() const
{
    return false;
}

bool DesktopVideoSource::is_screencast() const
{
    return true;
}

std::optional<bool> DesktopVideoSource::needs_denoising() const
{
    return false;
}

void DesktopVideoSource::report_error(std::string message) const
{
    if (on_error_) {
        on_error_(std::move(message));
    }
}

bool DesktopVideoSource::submit_bgra(std::span<const uint8_t> bgra,
    int width,
    int height,
    int stride,
    int64_t timestamp_us)
{
    if (width <= 0 || height <= 0
        || width > std::numeric_limits<int>::max() / 4
        || stride < width * 4
        || timestamp_us < 0
        || static_cast<size_t>(stride)
            > std::numeric_limits<size_t>::max()
                / static_cast<size_t>(height)
        || bgra.size()
            < static_cast<size_t>(stride) * static_cast<size_t>(height)) {
        return false;
    }

    const int max_width = max_width_;
    const int max_height = max_height_;
    std::vector<uint8_t> constrained;
    if (max_width > 0 && max_height > 0
        && (width > max_width || height > max_height)) {
        const auto fitted = fit_within(width, height, max_width, max_height);
        constrained.resize(static_cast<size_t>(fitted.width)
            * static_cast<size_t>(fitted.height) * 4);
        if (libyuv::ARGBScale(bgra.data(), stride, width, height,
                constrained.data(), fitted.width * 4, fitted.width,
                fitted.height, libyuv::kFilterBilinear)
            != 0) {
            return false;
        }
        bgra = constrained;
        width = fitted.width;
        height = fitted.height;
        stride = width * 4;
    }

    const auto adaptation = adapt(width, height, timestamp_us);
    if (!adaptation) {
        return false;
    }

    auto input = buffer_pool_.CreateI420Buffer(width, height);
    if (!input) {
        return false;
    }
    if (libyuv::ARGBToI420(bgra.data(), stride, input->MutableDataY(),
            input->StrideY(), input->MutableDataU(), input->StrideU(),
            input->MutableDataV(), input->StrideV(), width, height)
        != 0) {
        return false;
    }
    {
        std::scoped_lock lock(held_mutex_);
        held_frame_ = input;
    }
    emit(input, *adaptation, timestamp_us);
    return true;
}

std::optional<DesktopVideoSource::Adaptation> DesktopVideoSource::adapt(
    int width, int height, int64_t timestamp_us)
{
    Adaptation adaptation;
    if (!AdaptFrame(width, height, timestamp_us, &adaptation.width,
            &adaptation.height, &adaptation.crop_width,
            &adaptation.crop_height, &adaptation.crop_x, &adaptation.crop_y)) {
        return std::nullopt;
    }
    return adaptation;
}

void DesktopVideoSource::emit(
    const webrtc::scoped_refptr<webrtc::I420Buffer>& input,
    const Adaptation& adaptation,
    int64_t timestamp_us)
{
    webrtc::scoped_refptr<webrtc::I420BufferInterface> output = input;
    if (adaptation.crop_x != 0 || adaptation.crop_y != 0
        || adaptation.crop_width != input->width()
        || adaptation.crop_height != input->height()
        || adaptation.width != input->width()
        || adaptation.height != input->height()) {
        auto adapted = buffer_pool_.CreateI420Buffer(
            adaptation.width, adaptation.height);
        if (!adapted) {
            return;
        }
        adapted->CropAndScaleFrom(*input, adaptation.crop_x,
            adaptation.crop_y, adaptation.crop_width, adaptation.crop_height);
        output = std::move(adapted);
    }

    OnFrame(webrtc::VideoFrame::Builder()
            .set_video_frame_buffer(output)
            .set_timestamp_us(timestamp_us)
            .set_rotation(webrtc::kVideoRotation_0)
            .set_content_type(webrtc::VideoContentType::SCREENSHARE)
            .build());
}

// A viewer who joins while the window is away gets a key frame of it too.
void DesktopVideoSource::repeat_held_frame(int64_t timestamp_us)
{
    webrtc::scoped_refptr<webrtc::I420Buffer> held;
    {
        std::scoped_lock lock(held_mutex_);
        held = held_frame_;
    }
    if (!held) {
        return;
    }
    if (const auto adaptation = adapt(held->width(), held->height(), timestamp_us)) {
        emit(held, *adaptation, timestamp_us);
    }
}

bool DesktopVideoSource::portal_available()
{
#if defined(WEBRTC_USE_PIPEWIRE)
    return webrtc::BaseCapturerPipeWire::IsSupported();
#else
    return false;
#endif
}

std::unique_ptr<webrtc::DesktopCapturer> DesktopVideoSource::make_capturer(
    DesktopCaptureKind kind,
    [[maybe_unused]] WindowCaptureMethod window_method)
{
    auto options = webrtc::DesktopCaptureOptions::CreateDefault();
    switch (kind) {
    case DesktopCaptureKind::Screen:
        return webrtc::DesktopCapturer::CreateScreenCapturer(options);
    case DesktopCaptureKind::Window:
#if defined(RTC_ENABLE_WIN_WGC)
        // Where WGC is unsupported, WebRTC hands out the GDI capturer.
        options.set_allow_wgc_window_capturer(
            window_method == WindowCaptureMethod::Wgc);
#endif
        return webrtc::DesktopCapturer::CreateWindowCapturer(options);
    case DesktopCaptureKind::Portal:
#if defined(WEBRTC_USE_PIPEWIRE)
        // Only here: a PipeWire Screen or Window capturer would open the
        // picker as well, for every listing and thumbnail.
        options.set_allow_pipewire(true);
        return webrtc::DesktopCapturer::CreateGenericCapturer(options);
#else
        return nullptr;
#endif
    }
    LOG_ERROR() << "Desktop capture: unknown kind " << static_cast<int>(kind);
    return nullptr;
}

std::vector<DesktopCaptureSource> DesktopVideoSource::sources(
    DesktopCaptureKind kind)
{
    std::vector<DesktopCaptureSource> result;
    auto capturer = make_capturer(kind);
    if (!capturer) {
        return result;
    }
    webrtc::DesktopCapturer::SourceList native_sources;
    if (!capturer->GetSourceList(&native_sources)) {
        return result;
    }
    result.reserve(native_sources.size());
    for (auto& source : native_sources) {
        result.push_back({ static_cast<int64_t>(source.id),
            std::move(source.title) });
    }
    return result;
}

DesktopCaptureThumbnail DesktopVideoSource::grab_thumbnail(
    DesktopCaptureKind kind,
    int64_t source_id,
    int max_width,
    int max_height)
{
    const auto native_id = to_native_source_id(source_id);
    // Starting a portal capturer opens the picker; there is nothing to show
    // before the user has chosen.
    if (max_width <= 0 || max_height <= 0 || !native_id
        || kind == DesktopCaptureKind::Portal) {
        return { };
    }

    class OneShotCallback final : public webrtc::DesktopCapturer::Callback {
    public:
        void OnCaptureResult(webrtc::DesktopCapturer::Result next_result,
            std::unique_ptr<webrtc::DesktopFrame> next_frame) override
        {
            {
                std::scoped_lock lock(mutex);
                result = next_result;
                frame = std::move(next_frame);
                done = true;
            }
            ready.notify_one();
        }

        std::mutex mutex;
        std::condition_variable ready;
        webrtc::DesktopCapturer::Result result
            = webrtc::DesktopCapturer::Result::ERROR_TEMPORARY;
        std::unique_ptr<webrtc::DesktopFrame> frame;
        bool done = false;
    } callback;

    auto capturer = make_capturer(kind);
    if (!capturer || !capturer->SelectSource(*native_id)) {
        return { };
    }
    capturer->Start(&callback);
    capturer->CaptureFrame();
    std::unique_lock lock(callback.mutex);
    if (!callback.ready.wait_for(lock, std::chrono::seconds(2),
            [&callback] { return callback.done; })
        || callback.result != webrtc::DesktopCapturer::Result::SUCCESS
        || !callback.frame || !callback.frame->data()) {
        return { };
    }

    const int source_width = callback.frame->size().width();
    const int source_height = callback.frame->size().height();
    if (source_width <= 0 || source_height <= 0
        || callback.frame->stride() < source_width * 4) {
        return { };
    }
    const auto fitted
        = fit_within(source_width, source_height, max_width, max_height);
    DesktopCaptureThumbnail thumbnail;
    thumbnail.width = fitted.width;
    thumbnail.height = fitted.height;
    std::vector<uint8_t> bgra(static_cast<size_t>(thumbnail.width)
        * static_cast<size_t>(thumbnail.height) * 4);
    if (libyuv::ARGBScale(callback.frame->data(), callback.frame->stride(),
            source_width, source_height, bgra.data(), thumbnail.width * 4,
            thumbnail.width, thumbnail.height, libyuv::kFilterBilinear)
        != 0) {
        return { };
    }
    thumbnail.rgba.resize(bgra.size());
    if (libyuv::ARGBToABGR(bgra.data(), thumbnail.width * 4,
            thumbnail.rgba.data(), thumbnail.width * 4,
            thumbnail.width, thumbnail.height)
        != 0) {
        return { };
    }
    return thumbnail;
}

bool DesktopVideoSource::start_capture(DesktopCaptureKind kind,
    int64_t source_id,
    int max_fps,
    int max_width,
    int max_height,
    WindowCaptureMethod window_method)
{
    if (max_fps <= 0 || max_fps > 60 || max_width < 0 || max_height < 0
        || ((max_width == 0) != (max_height == 0))) {
        return false;
    }
    const auto native_id = to_native_source_id(source_id);
    if (!native_id) {
        return false;
    }

    stop_capture();
    max_width_ = max_width;
    max_height_ = max_height;
    capture_failed_ = false;
    capture_paused_ = false;
    capture_stop_ = false;
    hold_ = CaptureHold(CaptureHold::Clock::now());
#if defined(RTC_ENABLE_WIN_WGC)
    gdi_fallback_ = kind == DesktopCaptureKind::Window && window_method == WindowCaptureMethod::Wgc
        ? GdiFallback::Available
        : GdiFallback::Unavailable;
#else
    gdi_fallback_ = GdiFallback::Unavailable;
#endif
    auto ready = std::make_shared<std::promise<bool>>();
    auto ready_result = ready->get_future();
    {
        std::scoped_lock lock(capture_mutex_);
        capture_thread_ = std::thread(
            [this, kind, native_id = *native_id, max_fps, window_method,
                ready]() {
                bool ready_signaled = false;
                auto signal_ready = [&ready, &ready_signaled](bool value) {
                    if (!ready_signaled) {
                        ready->set_value(value);
                        ready_signaled = true;
                    }
                };
                try {
                    CaptureThreadContext thread_context;
                    auto capturer = make_capturer(kind, window_method);
                    if (!capturer) {
                        signal_ready(false);
                        report_error("Google WebRTC desktop capturer is unavailable");
                        return;
                    }
                    if (!capturer->SelectSource(native_id)) {
                        signal_ready(false);
                        report_error("Google WebRTC desktop source selection failed");
                        return;
                    }
                    capturer->SetMaxFrameRate(static_cast<uint32_t>(max_fps));
                    capturer->Start(this);
                    signal_ready(true);
                    // Only a window can be out of sight.
                    std::optional<WindowVisibility> visibility;
                    if (kind == DesktopCaptureKind::Window) {
                        visibility.emplace();
                    }
                    const auto interval
                        = std::chrono::microseconds(1'000'000 / max_fps);
                    auto deadline = std::chrono::steady_clock::now();
                    while (!capture_stop_ && !capture_failed_) {
                        thread_context.dispatch_pending();
                        if (take_gdi_fallback()) {
                            LOG_WARNING() << "Windows Graphics Capture failed; "
                                             "capturing the window with GDI";
                            capturer = make_capturer(kind, WindowCaptureMethod::Gdi);
                            if (!capturer || !capturer->SelectSource(native_id)) {
                                OnCaptureResult(
                                    webrtc::DesktopCapturer::Result::ERROR_PERMANENT,
                                    nullptr);
                                break;
                            }
                            capturer->SetMaxFrameRate(static_cast<uint32_t>(max_fps));
                            capturer->Start(this);
                        }
                        const auto now = CaptureHold::Clock::now();
                        // Nothing draws a window out of sight: rather than
                        // capture what it last left behind, keep its last
                        // live frame going.
                        if (visibility && visibility->hidden(native_id)) {
                            hold_.on_hidden();
                        } else if (hold_.should_probe(now)) {
                            capturer->CaptureFrame();
                        }
                        if (hold_.should_repeat(now)) {
                            repeat_held_frame(webrtc::TimeMicros());
                        }
                        // Stored before it is reported: what reads the
                        // capture on hearing of it finds it paused.
                        if (const bool paused = hold_.paused(); paused != capture_paused_) {
                            capture_paused_ = paused;
                            if (on_capture_paused_) {
                                on_capture_paused_(paused);
                            }
                        }
                        deadline = std::max(deadline + interval,
                            std::chrono::steady_clock::now());
                        std::this_thread::sleep_until(deadline);
                    }
                } catch (const std::exception& exception) {
                    signal_ready(false);
                    report_error(
                        std::string("Google WebRTC desktop capture failed: ")
                        + exception.what());
                } catch (...) {
                    signal_ready(false);
                    report_error("Google WebRTC desktop capture failed");
                }
            });
    }
    if (!ready_result.get()) {
        stop_capture();
        return false;
    }
    return true;
}

void DesktopVideoSource::stop_capture() noexcept
{
    std::thread old;
    {
        std::scoped_lock lock(capture_mutex_);
        capture_stop_ = true;
        old = std::move(capture_thread_);
    }
    if (old.joinable()) {
        old.join();
    }
    max_width_ = 0;
    max_height_ = 0;
    capture_paused_ = false;
    std::scoped_lock lock(held_mutex_);
    held_frame_ = nullptr;
}

// Once per capture, on the capture thread: the next round captures the
// window with GDI instead.
bool DesktopVideoSource::request_gdi_fallback()
{
    switch (gdi_fallback_) {
    case GdiFallback::Available:
        gdi_fallback_ = GdiFallback::Requested;
        return true;
    case GdiFallback::Unavailable:
    case GdiFallback::Requested:
        return false;
    }
    LOG_ERROR() << "Desktop capture: unknown GDI fallback " << static_cast<int>(gdi_fallback_);
    return false;
}

bool DesktopVideoSource::take_gdi_fallback()
{
    switch (gdi_fallback_) {
    case GdiFallback::Unavailable:
    case GdiFallback::Available:
        return false;
    case GdiFallback::Requested:
        gdi_fallback_ = GdiFallback::Unavailable;
        return true;
    }
    LOG_ERROR() << "Desktop capture: unknown GDI fallback " << static_cast<int>(gdi_fallback_);
    gdi_fallback_ = GdiFallback::Unavailable;
    return false;
}

bool DesktopVideoSource::capture_failed() const noexcept
{
    return capture_failed_;
}

bool DesktopVideoSource::capture_paused() const noexcept
{
    return capture_paused_;
}

void DesktopVideoSource::OnCaptureResult(
    webrtc::DesktopCapturer::Result result,
    std::unique_ptr<webrtc::DesktopFrame> frame)
{
    if (result == webrtc::DesktopCapturer::Result::ERROR_PERMANENT) {
        // WGC gives up on a window it has no first frame of, minimized from
        // the start, and on a D3D failure; a window that is really gone
        // fails with GDI as well.
        if (request_gdi_fallback()) {
            return;
        }
        capture_failed_ = true;
        report_error("Google WebRTC desktop capture failed permanently");
        if (on_capture_ended_) {
            on_capture_ended_();
        }
        return;
    }
    if (result != webrtc::DesktopCapturer::Result::SUCCESS || !frame
        || !frame->data() || frame->size().width() <= 0
        || frame->size().height() <= 0 || frame->stride() <= 0) {
        hold_.on_unavailable(CaptureHold::Clock::now());
        return;
    }
    // X11 and GDI stand a 1x1 frame in for a minimized window.
    if (frame->size().width() <= 1 && frame->size().height() <= 1) {
        hold_.on_hidden();
        return;
    }
    hold_.on_live(CaptureHold::Clock::now());
    (void)submit_bgra(
        std::span<const uint8_t>(frame->data(),
            static_cast<size_t>(frame->stride())
                * static_cast<size_t>(frame->size().height())),
        frame->size().width(), frame->size().height(), frame->stride(),
        webrtc::TimeMicros());
}

}

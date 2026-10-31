#include "media/video/screen/video_source.hpp"
#include "media/media_config.hpp"
#include "media/video/gpu/frame_geometry.hpp"

#include "utils/log.hpp"

#include "api/video/i420_buffer.h"
#include "libyuv/convert_argb.h"
#include "libyuv/convert_from_argb.h"
#include "libyuv/scale_argb.h"
#if !defined(__ANDROID__)
#include "modules/desktop_capture/desktop_frame.h"
#endif
#include "rtc_base/time_utils.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <future>
#include <limits>
#include <stdexcept>
#include <utility>

#if !defined(__ANDROID__)
namespace {
    using namespace driscord::media;
    using namespace driscord::media::detail;

    std::optional<webrtc::DesktopCapturer::SourceId> to_native_source_id(int64_t source_id) {
        const auto native_id = static_cast<webrtc::DesktopCapturer::SourceId>(source_id);
        if (static_cast<int64_t>(native_id) != source_id) {
            return std::nullopt;
        }
        return native_id;
    }

} // namespace
#endif

namespace driscord::media::detail {
    using Clock = utils::MetricsClock;

    DesktopVideoSource::DesktopVideoSource(ErrorCallback on_error,
                                           EndedCallback on_capture_ended,
                                           PausedCallback on_capture_paused,
                                           PreviewCallback on_preview,
                                           GpuDeviceProvider gpu_device,
                                           AdapterProvider render_adapter,
                                           int injected_max_fps)
        : VideoSource()
        , on_error_(std::move(on_error))
        , on_capture_ended_(std::move(on_capture_ended))
        , on_capture_paused_(std::move(on_capture_paused))
        , gpu_device_(std::move(gpu_device))
        , render_adapter_(std::move(render_adapter))
        , on_preview_(std::move(on_preview))
        , max_fps_(injected_max_fps) {
        if (injected_max_fps <= 0 || injected_max_fps > kMaxScreenFps)
            throw std::invalid_argument("unsupported injected screen frame rate");
    }

    DesktopVideoSource::~DesktopVideoSource() { stop_capture(); }

    bool DesktopVideoSource::is_screencast() const { return true; }

    std::optional<bool> DesktopVideoSource::needs_denoising() const { return false; }

    bool DesktopVideoSource::GetStats(Stats* stats) {
        std::scoped_lock lock(mutex_);
        if (!stats || frame_.input_size.first < 2 || frame_.input_size.second < 2)
            return false;
        stats->input_width = frame_.input_size.first;
        stats->input_height = frame_.input_size.second;
        return true;
    }

    void DesktopVideoSource::RequestRefreshFrame() {
        // Publish only from the capture thread, never from WebRTC's requesting thread.
        refresh_requested_.store(true, std::memory_order_relaxed);
    }

    void DesktopVideoSource::report_error(std::string message) const {
        if (on_error_) {
            on_error_(std::move(message));
        }
    }

    bool DesktopVideoSource::submit_bgra(std::span<const uint8_t> bgra,
                                         int width,
                                         int height,
                                         int stride,
                                         int64_t timestamp_us,
                                         Preview preview) {
        if (width <= 0 || height <= 0 || width > std::numeric_limits<int>::max() / 4 || stride < width * 4 ||
            timestamp_us < 0 ||
            static_cast<size_t>(stride) > std::numeric_limits<size_t>::max() / static_cast<size_t>(height) ||
            bgra.size() < static_cast<size_t>(stride) * static_cast<size_t>(height)) {
            return false;
        }

        if (preview == Preview::Include)
            publish_preview(bgra, width, height, stride, timestamp_us);

        std::pair<int, int> limits;
        {
            std::scoped_lock lock(mutex_);
            limits = frame_.max_resolution;
        }
        const auto [max_width, max_height] = limits;
        const auto fitted = max_width > 0 && max_height > 0 ? fit_within(width, height, max_width, max_height)
                                                            : FrameSize{width, height};
        const auto adaptation = adapt_frame(fitted.width, fitted.height, timestamp_us);
        {
            std::scoped_lock lock(mutex_);
            frame_.input_size = {fitted.width, fitted.height};
        }
        if (!adaptation) {
            return false;
        }
        const bool scaled = fitted.width != width || fitted.height != height;
        const uint8_t* source = bgra.data();
        int source_stride = stride;
        if (scaled) {
            const size_t scaled_stride = static_cast<size_t>(fitted.width) * 4;
            scaled_bgra_.resize(scaled_stride * static_cast<size_t>(fitted.height));
            if (libyuv::ARGBScale(bgra.data(),
                                  stride,
                                  width,
                                  height,
                                  scaled_bgra_.data(),
                                  static_cast<int>(scaled_stride),
                                  fitted.width,
                                  fitted.height,
                                  libyuv::kFilterBox) != 0) {
                return false;
            }
            source = scaled_bgra_.data();
            source_stride = static_cast<int>(scaled_stride);
        }
        auto input = convert_frame(CameraFrameView{
            .format = CameraPixelFormat::Bgra,
            .width = fitted.width,
            .height = fitted.height,
            .planes = {source},
            .strides = {source_stride},
            .plane_sizes = {static_cast<size_t>(source_stride) * static_cast<size_t>(fitted.height)},
        });
        if (!input) {
            return false;
        }
        {
            std::scoped_lock lock(mutex_);
            frame_.held_frame = input;
            frame_.held_source_size = {width, height};
        }
        return publish_screen_frame(input, *adaptation, timestamp_us);
    }

    bool DesktopVideoSource::submit_native(const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame,
                                           int64_t timestamp_us) {
        if (!frame || frame->width() <= 0 || frame->height() <= 0 || timestamp_us < 0) {
            return false;
        }
        std::pair<int, int> limits;
        {
            std::scoped_lock lock(mutex_);
            limits = frame_.max_resolution;
        }
        const auto [max_width, max_height] = limits;
        const auto fitted = max_width > 0 && max_height > 0
                                ? fit_within(frame->width(), frame->height(), max_width, max_height)
                                : FrameSize{frame->width(), frame->height()};
        const auto adaptation = adapt_frame(fitted.width, fitted.height, timestamp_us);
        {
            std::scoped_lock lock(mutex_);
            frame_.input_size = {fitted.width, fitted.height};
        }
        if (!adaptation) {
            return false;
        }
        auto input = frame;
        if (fitted.width != frame->width() || fitted.height != frame->height()) {
            input = frame->Scale(fitted.width, fitted.height);
            if (!input) {
                return false;
            }
        }
        {
            std::scoped_lock lock(mutex_);
            frame_.held_frame = input;
            frame_.held_source_size = {frame->width(), frame->height()};
        }
        return publish_screen_frame(input, *adaptation, timestamp_us);
    }

    void DesktopVideoSource::set_preview_enabled(bool enabled, bool full_resolution) {
        std::scoped_lock lock(mutex_);
        local_preview_mode_ = enabled ? (full_resolution ? LocalPreviewMode::FullResolution : LocalPreviewMode::Bounded)
                                      : LocalPreviewMode::Disabled;
        update_preview_mode();
        if (enabled)
            ++preview_refresh_generation_;
    }

    void DesktopVideoSource::set_remote_preview_enabled(bool enabled) {
        std::scoped_lock lock(mutex_);
        if (remote_preview_enabled_ == enabled)
            return;
        remote_preview_enabled_ = enabled;
        update_preview_mode();
    }

    void DesktopVideoSource::update_preview_mode() {
        const auto next = [this] {
            switch (local_preview_mode_) {
                case LocalPreviewMode::Disabled:
                    return remote_preview_enabled_ ? PreviewMode::Remote : PreviewMode::Disabled;
                case LocalPreviewMode::Bounded:
                    return remote_preview_enabled_ ? PreviewMode::BoundedAndRemote : PreviewMode::Bounded;
                case LocalPreviewMode::FullResolution:
                    return remote_preview_enabled_ ? PreviewMode::FullResolutionAndRemote : PreviewMode::FullResolution;
            }
            LOG_ERROR() << "update_preview_mode: invalid local preview mode " << static_cast<int>(local_preview_mode_);
            return PreviewMode::Disabled;
        }();
        if (preview_mode_.exchange(next) != next)
            ++preview_refresh_generation_;
    }

    FrameSize DesktopVideoSource::preview_size(int width, int height) const {
        const auto mode = preview_mode_.load();
        switch (mode) {
            case PreviewMode::Remote:
                return fit_within(width, height, kRemotePreviewMaxWidth, kRemotePreviewMaxHeight);
            case PreviewMode::Bounded:
            case PreviewMode::BoundedAndRemote:
                return fit_within(width, height, kLocalPreviewMaxWidth, kLocalPreviewMaxHeight);
            case PreviewMode::FullResolution:
            case PreviewMode::FullResolutionAndRemote:
                return {width, height};
            case PreviewMode::Disabled:
                return {};
        }
        LOG_ERROR() << "preview_size: invalid preview mode " << static_cast<int>(mode);
        return {};
    }

    bool DesktopVideoSource::preview_due(int64_t timestamp_us) {
        const auto mode = preview_mode_.load();
        if (mode == PreviewMode::Disabled || !on_preview_ || timestamp_us < 0)
            return false;
        const auto fps = [mode] {
            switch (mode) {
                case PreviewMode::Remote:
                    return kRemotePreviewMaxFps;
                case PreviewMode::Bounded:
                case PreviewMode::FullResolution:
                case PreviewMode::BoundedAndRemote:
                case PreviewMode::FullResolutionAndRemote:
                    return kLocalPreviewMaxFps;
                case PreviewMode::Disabled:
                    return 0;
            }
            LOG_ERROR() << "preview_due: invalid preview mode " << static_cast<int>(mode);
            return 0;
        }();
        if (fps <= 0)
            return false;
        const auto interval_us = 1'000'000 / fps;
        if (!preview_runtime_.deadline_us || preview_runtime_.deadline_fps != fps)
            preview_runtime_.deadline_us =
                preview_runtime_.last_timestamp_us ? *preview_runtime_.last_timestamp_us + interval_us : timestamp_us;
        preview_runtime_.deadline_fps = fps;
        constexpr auto tolerance_us =
            std::chrono::duration_cast<std::chrono::microseconds>(kRemotePreviewJitterTolerance).count();
        if (timestamp_us < *preview_runtime_.deadline_us - tolerance_us)
            return false;
        const auto missed = std::max<int64_t>(0, (timestamp_us - *preview_runtime_.deadline_us) / interval_us);
        *preview_runtime_.deadline_us += (missed + 1) * interval_us;
        preview_runtime_.last_timestamp_us = timestamp_us;
        return true;
    }

    void DesktopVideoSource::publish_preview(std::span<const uint8_t> bgra,
                                             int width,
                                             int height,
                                             int stride,
                                             int64_t timestamp_us) {
        if (width <= 1 || height <= 1 || width > std::numeric_limits<int>::max() / 4 || stride < width * 4 ||
            bgra.size() / static_cast<size_t>(height) < static_cast<size_t>(stride) || !preview_due(timestamp_us)) {
            return;
        }
        const auto size = preview_size(width, height);
        if (size.width <= 0 || size.height <= 0)
            return;
        const int row_bytes = size.width * 4;
        auto pixels = acquire_preview_pixels(static_cast<size_t>(row_bytes) * size.height);
        if (size.width != width || size.height != height) {
            if (libyuv::ARGBScale(bgra.data(),
                                  stride,
                                  width,
                                  height,
                                  pixels->data(),
                                  row_bytes,
                                  size.width,
                                  size.height,
                                  libyuv::kFilterBilinear) != 0)
                return;
        } else {
            for (int row = 0; row < height; ++row) {
                std::memcpy(pixels->data() + static_cast<size_t>(row) * row_bytes,
                            bgra.data() + static_cast<size_t>(row) * stride,
                            row_bytes);
            }
        }
        publish_preview(BgraVideoFrameView{
            .data = pixels->data(),
            .stride = row_bytes,
            .width = size.width,
            .height = size.height,
            .timestamp_us = timestamp_us,
            .keep_alive = pixels,
        });
    }

    DesktopVideoSource::PreviewPixels DesktopVideoSource::acquire_preview_pixels(size_t size) {
        for (auto& slot : preview_runtime_.pool) {
            if (slot && slot.use_count() == 1 && slot->size() == size)
                return slot;
        }
        for (auto& slot : preview_runtime_.pool) {
            if (!slot || slot.use_count() == 1) {
                slot = std::make_shared<std::vector<uint8_t>>(size);
                return slot;
            }
        }
        return std::make_shared<std::vector<uint8_t>>(size);
    }

    void DesktopVideoSource::publish_preview(VideoFrameView frame) {
        const auto mode = preview_mode_.load();
        if (mode == PreviewMode::Disabled || !on_preview_)
            return;
        const auto* bgra = std::get_if<BgraVideoFrameView>(&frame);
        // Discard a pending local readback after the local view has closed.
        if (mode == PreviewMode::Remote &&
            (!bgra || bgra->width > kRemotePreviewMaxWidth || bgra->height > kRemotePreviewMaxHeight))
            return;
        on_preview_(std::move(frame));
    }

    bool DesktopVideoSource::matches_held_source(int width, int height) {
        std::scoped_lock lock(mutex_);
        return frame_.held_frame && frame_.held_source_size == std::pair{width, height};
    }

    bool DesktopVideoSource::publish_screen_frame(const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame,
                                                  const Adaptation& adaptation,
                                                  int64_t timestamp_us) {
        const bool refresh = refresh_requested_.exchange(false, std::memory_order_relaxed);
        if (!publish_frame(frame, adaptation, timestamp_us, 0, output_color_space(CameraPixelFormat::Bgra))) {
            if (refresh)
                refresh_requested_.store(true, std::memory_order_relaxed);
            return false;
        }
        std::scoped_lock lock(mutex_);
        frame_.heartbeat.on_frame(CaptureHeartbeat::Clock::now());
        return true;
    }

    bool DesktopVideoSource::repeat_held_frame(int64_t timestamp_us) {
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> held;
        {
            std::scoped_lock lock(mutex_);
            held = frame_.held_frame;
        }
        if (!held) {
            return false;
        }
        if (const auto adaptation = adapt_frame(held->width(), held->height(), timestamp_us)) {
            return publish_screen_frame(held, *adaptation, timestamp_us);
        }
        return false;
    }

    void DesktopVideoSource::repeat_idle_frame(int64_t timestamp_us,
                                               const webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& latest_native) {
        {
            std::scoped_lock lock(mutex_);
            if ((!latest_native && !frame_.held_frame) ||
                !frame_.heartbeat.should_repeat(CaptureHeartbeat::Clock::now(),
                                                std::chrono::microseconds(1'000'000 / max_fps_.load()),
                                                refresh_requested_.load(std::memory_order_relaxed)))
                return;
        }
        // Adaptation can reject the newest WGC frame while every sender layer is off.
        // Retry that capture when it becomes due, even if no frame was accepted before.
        if (latest_native)
            (void) submit_native(latest_native, timestamp_us);
        else
            (void) repeat_held_frame(timestamp_us);
    }

#if !defined(__ANDROID__)
    std::vector<DesktopCaptureSource> DesktopVideoSource::sources(DesktopCaptureKind kind) {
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
            result.push_back({static_cast<int64_t>(source.id), std::move(source.title)});
        }
        return result;
    }

    DesktopCaptureThumbnail
    DesktopVideoSource::grab_thumbnail(DesktopCaptureKind kind, int64_t source_id, int max_width, int max_height) {
        const auto native_id = to_native_source_id(source_id);
        if (max_width <= 0 || max_height <= 0 || !native_id || kind == DesktopCaptureKind::Portal) {
            return {};
        }

        class OneShotCallback final : public webrtc::DesktopCapturer::Callback {
        public:
            void OnCaptureResult(webrtc::DesktopCapturer::Result next_result,
                                 std::unique_ptr<webrtc::DesktopFrame> next_frame) override {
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
            webrtc::DesktopCapturer::Result result = webrtc::DesktopCapturer::Result::ERROR_TEMPORARY;
            std::unique_ptr<webrtc::DesktopFrame> frame;
            bool done = false;
        } callback;

        auto capturer = make_capturer(kind);
        if (!capturer || !capturer->SelectSource(*native_id)) {
            return {};
        }
        capturer->Start(&callback);
        capturer->CaptureFrame();
        std::unique_lock lock(callback.mutex);
        if (!callback.ready.wait_for(lock, kThumbnailTimeout, [&callback] { return callback.done; }) ||
            callback.result != webrtc::DesktopCapturer::Result::SUCCESS || !callback.frame || !callback.frame->data()) {
            return {};
        }

        const int source_width = callback.frame->size().width();
        const int source_height = callback.frame->size().height();
        if (source_width <= 0 || source_height <= 0 || callback.frame->stride() < source_width * 4) {
            return {};
        }
        const auto fitted = fit_within(source_width, source_height, max_width, max_height);
        DesktopCaptureThumbnail thumbnail;
        thumbnail.width = fitted.width;
        thumbnail.height = fitted.height;
        std::vector<uint8_t> bgra(static_cast<size_t>(thumbnail.width) * static_cast<size_t>(thumbnail.height) * 4);
        if (libyuv::ARGBScale(callback.frame->data(),
                              callback.frame->stride(),
                              source_width,
                              source_height,
                              bgra.data(),
                              thumbnail.width * 4,
                              thumbnail.width,
                              thumbnail.height,
                              libyuv::kFilterBilinear) != 0) {
            return {};
        }
        thumbnail.rgba.resize(bgra.size());
        if (libyuv::ARGBToABGR(bgra.data(),
                               thumbnail.width * 4,
                               thumbnail.rgba.data(),
                               thumbnail.width * 4,
                               thumbnail.width,
                               thumbnail.height) != 0) {
            return {};
        }
        return thumbnail;
    }

    bool DesktopVideoSource::start_capture(DesktopCaptureKind kind,
                                           int64_t source_id,
                                           int max_fps,
                                           int max_width,
                                           int max_height,
                                           WindowCaptureMethod window_method) {
        if (max_fps <= 0 || max_fps > kMaxScreenFps || max_width < 0 || max_height < 0 ||
            ((max_width == 0) != (max_height == 0))) {
            return false;
        }
        const auto native_id = to_native_source_id(source_id);
        if (!native_id) {
            return false;
        }

        stop_capture();
        max_fps_ = max_fps;
        capture_state_ = CaptureState::Running;
        hold_ = CaptureHold(CaptureHold::Clock::now());
        refresh_requested_.store(false, std::memory_order_relaxed);
        auto ready = std::make_shared<std::promise<bool>>();
        auto ready_result = ready->get_future();
        {
            std::scoped_lock lock(mutex_);
            frame_.max_resolution = {max_width, max_height};
            frame_.heartbeat = CaptureHeartbeat{};
            capture_thread_ = std::thread([this, kind, native_id = *native_id, max_fps, window_method, ready]() {
                bool ready_signaled = false;
                auto signal_ready = [&ready, &ready_signaled](bool value) {
                    if (!ready_signaled) {
                        ready->set_value(value);
                        ready_signaled = true;
                    }
                };
                try {
                    run_capture(kind, native_id, max_fps, window_method, signal_ready);
                } catch (const std::exception& exception) {
                    signal_ready(false);
                    report_error(std::string("Google WebRTC desktop capture failed: ") + exception.what());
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
#endif

    bool DesktopVideoSource::capture_tick(const std::function<void()>& probe,
                                          bool hidden,
                                          int max_fps,
                                          Clock::time_point& deadline,
                                          const std::function<bool(Clock::time_point)>& wait_for_frame) {
        if (capture_state_ != CaptureState::Running && capture_state_ != CaptureState::Paused) {
            return false;
        }
        const auto now = CaptureHold::Clock::now();
        if (hidden) {
            hold_.on_hidden();
        } else if (hold_.should_probe(now)) {
            probe();
        }
        const bool refreshed =
            refresh_requested_.load(std::memory_order_relaxed) && repeat_held_frame(webrtc::TimeMicros());
        if (hold_.should_repeat(now) && !refreshed) {
            (void) repeat_held_frame(webrtc::TimeMicros());
        }
        const bool paused = hold_.paused();
        auto previous = paused ? CaptureState::Running : CaptureState::Paused;
        if (capture_state_.compare_exchange_strong(previous, paused ? CaptureState::Paused : CaptureState::Running) &&
            on_capture_paused_) {
            on_capture_paused_(paused);
        }
        deadline = std::max(deadline + std::chrono::microseconds(1'000'000 / max_fps), Clock::now());
        if (wait_for_frame && !paused) {
            // Follow frame arrival; idle/paused capture keeps its periodic probes.
            if (wait_for_frame(deadline))
                deadline = Clock::now();
        } else {
            wait_until(deadline);
        }
        return capture_state_ == CaptureState::Running || capture_state_ == CaptureState::Paused;
    }

    void DesktopVideoSource::stop_capture() noexcept {
        std::thread old;
        {
            std::scoped_lock lock(mutex_);
            const auto previous = capture_state_.exchange(CaptureState::Stopped);
            if (previous == CaptureState::Failed || previous == CaptureState::FailedPaused ||
                previous == CaptureState::StoppedFailed) {
                capture_state_ = CaptureState::StoppedFailed;
            }
            old = std::move(capture_thread_);
        }
        if (old.joinable()) {
            old.join();
        }
        std::scoped_lock lock(mutex_);
        capture_metrics_ = {};
        frame_ = {};

        preview_runtime_.last_timestamp_us.reset();
        preview_runtime_.deadline_us.reset();
        preview_runtime_.deadline_fps = 0;

        refresh_requested_.store(false, std::memory_order_relaxed);
    }

    void DesktopVideoSource::begin_capture_metrics() {
        std::function<std::optional<CaptureMetrics>(bool)> metrics;
        {
            std::scoped_lock lock(mutex_);
            metrics = capture_metrics_;
        }

        if (metrics)
            (void) metrics(true);
    }

    std::optional<CaptureMetrics> DesktopVideoSource::finish_capture_metrics() {
        std::function<std::optional<CaptureMetrics>(bool)> metrics;
        {
            std::scoped_lock lock(mutex_);
            metrics = capture_metrics_;
        }

        return metrics ? metrics(false) : std::nullopt;
    }

    int DesktopVideoSource::max_fps() const noexcept { return max_fps_.load(); }

    bool DesktopVideoSource::capture_failed() const noexcept {
        const auto current = capture_state_.load();
        return current == CaptureState::Failed || current == CaptureState::FailedPaused ||
               current == CaptureState::StoppedFailed;
    }

    bool DesktopVideoSource::capture_paused() const noexcept {
        const auto current = capture_state_.load();
        return current == CaptureState::Paused || current == CaptureState::FailedPaused;
    }

#if !defined(__ANDROID__)
    void DesktopVideoSource::OnCaptureResult(webrtc::DesktopCapturer::Result result,
                                             std::unique_ptr<webrtc::DesktopFrame> frame) {
        if (result == webrtc::DesktopCapturer::Result::ERROR_PERMANENT) {
            auto previous = capture_state_.load();
            while (!capture_state_.compare_exchange_weak(
                previous,
                previous == CaptureState::Stopped || previous == CaptureState::StoppedFailed
                    ? CaptureState::StoppedFailed
                : previous == CaptureState::Paused || previous == CaptureState::FailedPaused
                    ? CaptureState::FailedPaused
                    : CaptureState::Failed)) {
            }
            report_error("Google WebRTC desktop capture failed permanently");
            if (on_capture_ended_) {
                on_capture_ended_();
            }
            return;
        }
        if (result != webrtc::DesktopCapturer::Result::SUCCESS || !frame || !frame->data() ||
            frame->size().width() <= 0 || frame->size().height() <= 0 || frame->stride() <= 0) {
            hold_.on_unavailable(CaptureHold::Clock::now());
            return;
        }
        if (frame->size().width() <= 1 && frame->size().height() <= 1) {
            hold_.on_hidden();
            return;
        }
        hold_.on_live(CaptureHold::Clock::now());
        if (frame->updated_region().is_empty() && matches_held_source(frame->size().width(), frame->size().height())) {
            repeat_idle_frame(webrtc::TimeMicros());
            return;
        }
        (void) submit_bgra(std::span<const uint8_t>(frame->data(),
                                                    static_cast<size_t>(frame->stride()) *
                                                        static_cast<size_t>(frame->size().height())),
                           frame->size().width(),
                           frame->size().height(),
                           frame->stride(),
                           webrtc::TimeMicros(),
#ifdef _WIN32
                           Preview::Skip);
#else
                           Preview::Include);
#endif
    }
#endif

} // namespace driscord::media::detail

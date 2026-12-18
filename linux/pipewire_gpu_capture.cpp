#include "media/video/screen/linux/pipewire_gpu_capture.hpp"

#include "rtc_base/time_utils.h"
#include "utils/log.hpp"

#include <chrono>
#include <utility>

namespace driscord::media::detail {
    using Clock = utils::MetricsClock;

    PipeWireGpuCapture::PipeWireGpuCapture(std::unique_ptr<DmaBufConverter> converter, FrameSize max_size, int max_fps)
        : converter_(std::move(converter))
        , max_size_(max_size)
        , rate_(max_fps) {}

    bool PipeWireGpuCapture::OnDmaBufFrame(const webrtc::SharedScreenCastStream::DmaBufFrame& frame) {
        if (frame.content.is_empty() || frame.planes.empty() || frame.drm_format == 0)
            return false;

        uint64_t generation = 0;
        uint64_t thumbnail_generation = 0;
        std::optional<Clock::time_point> received;
        {
            std::scoped_lock lock(mutex_);
            if (state_ != State::Running)
                return false;

            ++diagnostic_metrics_.received;
            diagnostic_metrics_.upstream_skipped += frame.skipped_buffers;
            diagnostic_metrics_.source_width = frame.content.width();
            diagnostic_metrics_.source_height = frame.content.height();
            generation = metrics_generation_;
            if (stats_) {
                received = Clock::now();
                stats_->upstream_skipped += frame.skipped_buffers;
                if (last_pts_ns_ >= 0 && frame.pts_ns > last_pts_ns_)
                    stats_->pts_intervals.add(std::chrono::nanoseconds(frame.pts_ns - last_pts_ns_));
                last_pts_ns_ = frame.pts_ns;
                if (stats_->received++ > 0)
                    stats_->intervals.add(*received - last_received_);
                last_received_ = *received;
            }

            const auto now = webrtc::TimeNanos();
            if (rate_.ShouldDropFrame(now)) {
                ++diagnostic_metrics_.rate_limited;
                if (stats_)
                    ++stats_->rate_limited;
                return true;
            }
            if (!thumbnail_ && now / 1000 >= thumbnail_after_us_)
                thumbnail_generation = thumbnail_generation_;
        }

        const auto target =
            fit_nv12_within(frame.content.width(), frame.content.height(), max_size_.width, max_size_.height);
        const auto conversion_started = received ? Clock::now() : Clock::time_point{};
        BgraVideoFrameView thumbnail{};
        auto converted = converter_->convert(frame, target, thumbnail_generation ? &thumbnail : nullptr);
        const auto conversion_finished = received ? Clock::now() : Clock::time_point{};
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> released;
        std::unique_lock lock(mutex_);

        const bool measured = stats_ && generation == metrics_generation_ && received;
        if (measured)
            stats_->conversion.add(conversion_finished - conversion_started);

        if (!converted) {
            ++diagnostic_metrics_.conversion_failed;
            if (measured)
                ++stats_->conversion_failed;
            if (state_ != State::Running)
                return false;
            state_ = State::Failed;
            released = std::move(latest_);
            lock.unlock();
            ready_.notify_one();
            LOG_WARNING() << "Screen capture: PipeWire DMA-BUF conversion failed: " << converted.error();
            return false;
        }
        if (!*converted) {
            ++diagnostic_metrics_.no_slot;
            if (measured)
                ++stats_->no_slot;
            if (!warned_no_slot_) {
                warned_no_slot_ = true;
                lock.unlock();
                LOG_WARNING() << "Screen capture: no free GPU frame slot; dropping PipeWire frames";
            }
            return true;
        }

        ++diagnostic_metrics_.converted;
        if (measured)
            ++stats_->converted;
        if (state_ == State::Running) {
            if (latest_)
                ++diagnostic_metrics_.replaced;
            if (latest_ && measured)
                ++stats_->replaced;
            released = std::move(latest_);
            latest_ = std::move(*converted);
            // A newer video frame may replace latest_ before the capture thread polls.
            if (thumbnail_generation && thumbnail_generation == thumbnail_generation_)
                thumbnail_ = Thumbnail{std::move(thumbnail)};
            else if (thumbnail_)
                thumbnail_->superseded = true;
            latest_generation_ = measured ? generation : 0;
            if (measured)
                latest_received_ = *received;
            ready_.notify_one();
        }
        return true;
    }

    void PipeWireGpuCapture::request_thumbnail(uint64_t generation, int64_t after_us) {
        std::scoped_lock lock(mutex_);
        if (thumbnail_generation_ != generation)
            thumbnail_.reset();
        thumbnail_generation_ = generation;
        thumbnail_after_us_ = after_us;
    }

    PipeWireGpuCapture::Poll PipeWireGpuCapture::poll(webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame,
                                                      std::optional<Thumbnail>* thumbnail) {
        std::scoped_lock lock(mutex_);
        if (state_ == State::Failed) {
            state_ = State::FailureReported;
            return Poll::Failed;
        }
        if (!latest_)
            return Poll::NoFrame;

        frame = std::move(latest_);
        if (thumbnail) {
            *thumbnail = std::exchange(thumbnail_, std::nullopt);
            if (*thumbnail)
                thumbnail_generation_ = 0;
        }
        ++diagnostic_metrics_.consumed;
        if (stats_ && latest_generation_ == metrics_generation_) {
            ++stats_->consumed;
            stats_->age.add(Clock::now() - latest_received_);
        }
        return Poll::Frame;
    }

    bool PipeWireGpuCapture::wait_until(Clock::time_point deadline) {
        std::unique_lock lock(mutex_);
        const bool woken = ready_.wait_until(lock, deadline, [this] {
            return latest_ || state_ != State::Running || wake_generation_ != observed_wake_generation_;
        });
        observed_wake_generation_ = wake_generation_;
        return woken && (latest_ || state_ != State::Running);
    }

    void PipeWireGpuCapture::wake() {
        {
            std::scoped_lock lock(mutex_);
            ++wake_generation_;
        }
        ready_.notify_one();
    }

    void PipeWireGpuCapture::disable() {
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> released;
        std::scoped_lock lock(mutex_);
        if (state_ != State::Running)
            return;
        state_ = State::Disabled;
        released = std::move(latest_);
        ready_.notify_one();
    }

    bool PipeWireGpuCapture::active() const {
        std::scoped_lock lock(mutex_);
        return state_ == State::Running;
    }

    PipeWireGpuCapture::Stats PipeWireGpuCapture::diagnostic_metrics() const {
        std::scoped_lock lock(mutex_);
        return diagnostic_metrics_;
    }

    void PipeWireGpuCapture::begin_metrics() {
        std::scoped_lock lock(mutex_);
        stats_ = std::make_unique<Stats>();
        ++metrics_generation_;
        last_pts_ns_ = -1;
    }

    std::optional<PipeWireGpuCapture::Stats> PipeWireGpuCapture::finish_metrics() {
        std::scoped_lock lock(mutex_);
        if (!stats_)
            return std::nullopt;

        Stats result = std::move(*stats_);
        stats_.reset();
        return result;
    }

} // namespace driscord::media::detail

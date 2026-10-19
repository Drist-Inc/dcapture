#include "media/video/screen/pipewire_gpu_capture_linux.hpp"

#include "rtc_base/time_utils.h"
#include "utils/log.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

namespace driscord::media::detail {

    PipeWireGpuCapture::PipeWireGpuCapture(std::unique_ptr<DmaBufConverter> converter, FrameSize max_size, int max_fps)
        : converter_(std::move(converter))
        , max_size_(max_size)
        , rate_(max_fps) {}

    PipeWireGpuCapture::~PipeWireGpuCapture() {
        const auto measured = stats();
        LOG_INFO() << "PipeWire GPU capture: received=" << measured.received
                   << " rate_limited=" << measured.rate_limited << " converted=" << measured.converted
                   << " replaced=" << measured.replaced << " consumed=" << measured.consumed
                   << " no_slot=" << measured.no_slot << " received_span_us=" << measured.received_span_us
                   << " conversion_us=" << measured.conversion_us
                   << " conversion_max_us=" << measured.conversion_max_us;
    }

    bool PipeWireGpuCapture::OnDmaBufFrame(const webrtc::SharedScreenCastStream::DmaBufFrame& frame) {
        if (frame.content.is_empty() || frame.planes.empty() || frame.drm_format == 0)
            return false;
        const auto received = std::chrono::steady_clock::now();
        {
            std::scoped_lock lock(mutex_);
            if (state_ != State::Running)
                return false;
            stats_.upstream_skipped += frame.skipped_buffers;
            if (last_pts_ns_ >= 0 && frame.pts_ns > last_pts_ns_)
                stats_.pts_intervals.add(std::chrono::nanoseconds(frame.pts_ns - last_pts_ns_));
            last_pts_ns_ = frame.pts_ns;
            if (stats_.received++ == 0)
                first_received_ = received;
            else
                stats_.intervals.add(received - last_received_);
            last_received_ = received;
            stats_.received_span_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(received - first_received_).count());
            if (rate_.ShouldDropFrame(webrtc::TimeNanos())) {
                ++stats_.rate_limited;
                return true;
            }
        }
        const auto target =
            fit_nv12_within(frame.content.width(), frame.content.height(), max_size_.width, max_size_.height);
        const auto started = std::chrono::steady_clock::now();
        DmaBufTimings timings;
        auto converted = converter_->convert(frame, target, timings);
        const auto elapsed = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> released;
        std::unique_lock lock(mutex_);
        stats_.conversion.add(std::chrono::microseconds(elapsed));
        stats_.conversion_us += elapsed;
        stats_.conversion_max_us = std::max(stats_.conversion_max_us, elapsed);
        if (!converted) {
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
            if (++stats_.no_slot == 1) {
                lock.unlock();
                LOG_WARNING() << "Screen capture: no free GPU frame slot; dropping PipeWire frames";
            }
            return true;
        }
        stats_.import_time.add(timings.import_time);
        stats_.render_submit_time.add(timings.render_submit_time);
        stats_.cuda_map_time.add(timings.cuda_map_time);
        stats_.copy_submit_time.add(timings.copy_submit_time);
        stats_.sync_time.add(timings.sync_time);
        stats_.release_time.add(timings.release_time);
        ++stats_.converted;
        if (state_ == State::Running) {
            if (latest_)
                ++stats_.replaced;
            released = std::move(latest_);
            latest_ = std::move(*converted);
            latest_received_ = received;
            ready_.notify_one();
        }
        return true;
    }

    PipeWireGpuCapture::Poll PipeWireGpuCapture::poll(webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame) {
        std::scoped_lock lock(mutex_);
        if (state_ == State::Failed) {
            state_ = State::FailureReported;
            return Poll::Failed;
        }
        if (!latest_)
            return Poll::NoFrame;
        frame = std::move(latest_);
        ++stats_.consumed;
        stats_.age.add(std::chrono::steady_clock::now() - latest_received_);
        return Poll::Frame;
    }

    bool PipeWireGpuCapture::wait_until(std::chrono::steady_clock::time_point deadline) {
        std::unique_lock lock(mutex_);
        return ready_.wait_until(lock, deadline, [this] { return latest_ || state_ != State::Running; });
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

    PipeWireGpuCapture::Stats PipeWireGpuCapture::stats(bool reset) {
        std::scoped_lock lock(mutex_);
        const auto result = stats_;
        if (reset) {
            stats_ = {};
            last_pts_ns_ = -1;
        }
        return result;
    }

} // namespace driscord::media::detail

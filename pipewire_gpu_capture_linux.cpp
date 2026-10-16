#include "media/video/screen/pipewire_gpu_capture_linux.hpp"

#include "utils/log.hpp"

#include <utility>

namespace driscord::media::detail {

    PipeWireGpuCapture::PipeWireGpuCapture(std::unique_ptr<DmaBufConverter> converter, FrameSize max_size)
        : converter_(std::move(converter))
        , max_size_(max_size) {}

    PipeWireGpuCapture::~PipeWireGpuCapture() = default;

    bool PipeWireGpuCapture::OnDmaBufFrame(const webrtc::SharedScreenCastStream::DmaBufFrame& frame) {
        if (frame.content.is_empty() || frame.planes.empty() || frame.drm_format == 0 || !active())
            return false;
        const auto target =
            fit_nv12_within(frame.content.width(), frame.content.height(), max_size_.width, max_size_.height);
        auto converted = converter_->convert(frame, target);
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> released;
        std::unique_lock lock(mutex_);
        if (!converted) {
            if (state_ != State::Running)
                return false;
            state_ = State::Failed;
            released = std::move(latest_);
            lock.unlock();
            LOG_WARNING() << "Screen capture: PipeWire DMA-BUF conversion failed: " << converted.error();
            return false;
        }
        if (!*converted) {
            if (++dropped_ == 1) {
                lock.unlock();
                LOG_WARNING() << "Screen capture: no free GPU frame slot; dropping PipeWire frames";
            }
            return true;
        }
        if (state_ == State::Running) {
            released = std::move(latest_);
            latest_ = std::move(*converted);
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
        return Poll::Frame;
    }

    void PipeWireGpuCapture::disable() {
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> released;
        std::scoped_lock lock(mutex_);
        if (state_ != State::Running)
            return;
        state_ = State::Disabled;
        released = std::move(latest_);
    }

    bool PipeWireGpuCapture::active() const {
        std::scoped_lock lock(mutex_);
        return state_ == State::Running;
    }

} // namespace driscord::media::detail

#pragma once

#include "media/video/gpu/frame_geometry.hpp"

#include "api/scoped_refptr.h"
#include "api/video/video_frame_buffer.h"
#include "modules/desktop_capture/linux/wayland/shared_screencast_stream.h"

#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <string>

namespace driscord::media::detail {

    class DmaBufConverter {
    public:
        virtual ~DmaBufConverter() = default;
        [[nodiscard]] virtual std::expected<webrtc::scoped_refptr<webrtc::VideoFrameBuffer>, std::string>
        convert(const webrtc::SharedScreenCastStream::DmaBufFrame& frame, FrameSize target) = 0;
    };

    class PipeWireGpuCapture final : public webrtc::SharedScreenCastStream::DmaBufConsumer {
    public:
        enum class Poll
        {
            NoFrame,
            Frame,
            Failed,
        };

        PipeWireGpuCapture(std::unique_ptr<DmaBufConverter> converter, FrameSize max_size);
        ~PipeWireGpuCapture() override;
        PipeWireGpuCapture(const PipeWireGpuCapture&) = delete;
        PipeWireGpuCapture& operator=(const PipeWireGpuCapture&) = delete;

        bool OnDmaBufFrame(const webrtc::SharedScreenCastStream::DmaBufFrame& frame) override;
        [[nodiscard]] Poll poll(webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame);
        void disable();
        [[nodiscard]] bool active() const;

    private:
        enum class State
        {
            Running,
            Disabled,
            Failed,
            FailureReported,
        };

        const std::unique_ptr<DmaBufConverter> converter_;
        const FrameSize max_size_;
        mutable std::mutex mutex_;
        State state_ = State::Running;
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> latest_;
        uint64_t dropped_ = 0;
    };

} // namespace driscord::media::detail

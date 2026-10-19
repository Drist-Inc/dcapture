#pragma once

#include "media/video/gpu/frame_geometry.hpp"
#include "media/video/screen/capture.hpp"

#include "api/scoped_refptr.h"
#include "api/video/video_frame_buffer.h"
#include "common_video/framerate_controller.h"
#include "modules/desktop_capture/linux/wayland/shared_screencast_stream.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <string>

namespace driscord::media::detail {

    struct DmaBufTimings {
        std::chrono::steady_clock::duration import_time{};
        std::chrono::steady_clock::duration render_submit_time{};
        std::chrono::steady_clock::duration cuda_map_time{};
        std::chrono::steady_clock::duration copy_submit_time{};
        std::chrono::steady_clock::duration sync_time{};
        std::chrono::steady_clock::duration release_time{};
    };

    class DmaBufConverter {
    public:
        virtual ~DmaBufConverter() = default;
        [[nodiscard]] virtual std::expected<webrtc::scoped_refptr<webrtc::VideoFrameBuffer>, std::string>
        convert(const webrtc::SharedScreenCastStream::DmaBufFrame& frame, FrameSize target, DmaBufTimings& timings) = 0;
    };

    class PipeWireGpuCapture final : public webrtc::SharedScreenCastStream::DmaBufConsumer {
    public:
        enum class Poll
        {
            NoFrame,
            Frame,
            Failed,
        };

        using Stats = CaptureMetrics;

        PipeWireGpuCapture(std::unique_ptr<DmaBufConverter> converter, FrameSize max_size, int max_fps);
        ~PipeWireGpuCapture() override;
        PipeWireGpuCapture(const PipeWireGpuCapture&) = delete;
        PipeWireGpuCapture& operator=(const PipeWireGpuCapture&) = delete;

        bool OnDmaBufFrame(const webrtc::SharedScreenCastStream::DmaBufFrame& frame) override;
        [[nodiscard]] Poll poll(webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame);
        bool wait_until(std::chrono::steady_clock::time_point deadline);
        void disable();
        [[nodiscard]] bool active() const;
        [[nodiscard]] Stats stats(bool reset = false);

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
        webrtc::FramerateController rate_;
        mutable std::mutex mutex_;
        std::condition_variable ready_;
        State state_ = State::Running;
        webrtc::scoped_refptr<webrtc::VideoFrameBuffer> latest_;
        Stats stats_;
        std::chrono::steady_clock::time_point first_received_;
        std::chrono::steady_clock::time_point last_received_;
        std::chrono::steady_clock::time_point latest_received_;
        int64_t last_pts_ns_ = -1;
    };

} // namespace driscord::media::detail

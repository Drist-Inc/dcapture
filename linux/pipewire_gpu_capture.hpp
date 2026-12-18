#pragma once

#include "media/video/gpu/frame_geometry.hpp"
#include "media/video/screen/capture.hpp"
#include "utils/metrics.hpp"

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
#include <optional>
#include <string>

namespace driscord::media::detail {

    class DmaBufConverter {
    public:
        virtual ~DmaBufConverter() = default;
        [[nodiscard]] virtual std::expected<webrtc::scoped_refptr<webrtc::VideoFrameBuffer>, std::string>
        convert(const webrtc::SharedScreenCastStream::DmaBufFrame& frame,
                FrameSize target,
                BgraVideoFrameView* thumbnail = nullptr) = 0;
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
        struct Thumbnail {
            BgraVideoFrameView pixels{};
            bool superseded = false;
        };

        PipeWireGpuCapture(std::unique_ptr<DmaBufConverter> converter, FrameSize max_size, int max_fps);
        ~PipeWireGpuCapture() override = default;
        PipeWireGpuCapture(const PipeWireGpuCapture&) = delete;
        PipeWireGpuCapture& operator=(const PipeWireGpuCapture&) = delete;

        bool OnDmaBufFrame(const webrtc::SharedScreenCastStream::DmaBufFrame& frame) override;
        [[nodiscard]] Poll poll(webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame,
                                std::optional<Thumbnail>* thumbnail = nullptr);
        void request_thumbnail(uint64_t generation, int64_t after_us);
        bool wait_until(utils::MetricsClock::time_point deadline);
        void wake();
        void disable();
        [[nodiscard]] bool active() const;
        [[nodiscard]] Stats diagnostic_metrics() const;
        void begin_metrics();
        [[nodiscard]] std::optional<Stats> finish_metrics();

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
        uint64_t thumbnail_generation_ = 0;
        int64_t thumbnail_after_us_ = 0;
        std::optional<Thumbnail> thumbnail_;
        std::unique_ptr<Stats> stats_;
        Stats diagnostic_metrics_;
        uint64_t metrics_generation_ = 0;
        uint64_t latest_generation_ = 0;
        uint64_t wake_generation_ = 0;
        uint64_t observed_wake_generation_ = 0;
        bool warned_no_slot_ = false;
        utils::MetricsClock::time_point last_received_;
        utils::MetricsClock::time_point latest_received_;
        int64_t last_pts_ns_ = -1;
    };

} // namespace driscord::media::detail

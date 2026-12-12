#pragma once

#include "media/video/gpu/frame_geometry.hpp"
#include "utils/metrics.hpp"

#include "api/scoped_refptr.h"
#include "api/video/video_frame_buffer.h"

#include <cstdint>
#include <expected>
#include <memory>
#include <string>

namespace driscord::media::detail {

    class SckCapture final {
    public:
        enum class Poll
        {
            NoFrame,
            Frame,
            Failed,
        };

        [[nodiscard]] static std::expected<std::unique_ptr<SckCapture>, std::string>
        start(int64_t display_id, FrameSize max_size, int max_fps);
        ~SckCapture();
        SckCapture(const SckCapture&) = delete;
        SckCapture& operator=(const SckCapture&) = delete;

        [[nodiscard]] Poll poll(webrtc::scoped_refptr<webrtc::VideoFrameBuffer>& frame);
        [[nodiscard]] bool wait_until(utils::MetricsClock::time_point deadline);

        struct Impl;
        explicit SckCapture(std::unique_ptr<Impl> impl);

    private:
        std::unique_ptr<Impl> impl_;
    };

} // namespace driscord::media::detail

#pragma once

#include "media/video/gpu/windows/d3d11_frame_buffer.hpp"
#include "media/video/screen/capture.hpp"
#include "utils/metrics.hpp"

#include "api/scoped_refptr.h"

#include <cstdint>
#include <expected>
#include <memory>
#include <string>

namespace driscord::media::detail {

    class WgcTextureCapture final {
    public:
        enum class Poll
        {
            NoFrame,
            Frame,
            Failed
        };

        [[nodiscard]] static bool supported();
        [[nodiscard]] static std::expected<std::unique_ptr<WgcTextureCapture>, std::string>
        start(std::shared_ptr<D3dDevice> d3d, DesktopCaptureKind kind, int64_t source_id, int max_fps);

        ~WgcTextureCapture();
        WgcTextureCapture(const WgcTextureCapture&) = delete;
        WgcTextureCapture& operator=(const WgcTextureCapture&) = delete;

        [[nodiscard]] Poll poll(webrtc::scoped_refptr<D3d11FrameBuffer>& frame);
        [[nodiscard]] bool wait_for_frame(utils::MetricsClock::duration timeout, void* wake_handle = nullptr);

    private:
        struct Impl;
        explicit WgcTextureCapture(std::unique_ptr<Impl> impl);

        std::unique_ptr<Impl> impl_;
    };

} // namespace driscord::media::detail

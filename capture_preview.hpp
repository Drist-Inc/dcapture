#pragma once

#include "media/types.hpp"
#include <functional>
#include <memory>
#include <optional>

namespace webrtc {
    class DesktopCapturer;
    class DesktopFrame;
} // namespace webrtc

namespace driscord::media::detail {
    std::optional<BgraVideoFrameView> stream_thumbnail(const BgraVideoFrameView& frame);
    bool preview_frame_valid(const BgraVideoFrameView& frame);
#if !defined(__ANDROID__)
    std::unique_ptr<webrtc::DesktopCapturer>
    make_preview_capturer(std::unique_ptr<webrtc::DesktopCapturer> capturer,
                          std::function<void(const webrtc::DesktopFrame&)> on_preview);
#endif
} // namespace driscord::media::detail

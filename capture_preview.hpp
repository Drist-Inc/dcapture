#pragma once

#include <functional>
#include <memory>

namespace webrtc {
    class DesktopCapturer;
    class DesktopFrame;
} // namespace webrtc

namespace driscord::media::detail {
    std::unique_ptr<webrtc::DesktopCapturer>
    make_preview_capturer(std::unique_ptr<webrtc::DesktopCapturer> capturer,
                          std::function<void(const webrtc::DesktopFrame&)> on_preview);
}

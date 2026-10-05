#pragma once

#include "api/gen/schemas.hpp"
#include "config.hpp"
#include "media/stats.hpp"
#include "media/types.hpp"
#include "utils/log.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace driscord::media {

class WebRtcRuntime;
class ScreenCapture;

enum class DesktopCaptureKind {
    Screen,
    Window,
    Portal,
};

enum class WindowCaptureMethod {
    Wgc,
    Gdi,
};

inline constexpr WindowCaptureMethod kDefaultWindowCaptureMethod = WindowCaptureMethod::Wgc;

inline std::string_view window_capture_method_name(WindowCaptureMethod method)
{
    switch (method) {
    case WindowCaptureMethod::Wgc:
        return "wgc";
    case WindowCaptureMethod::Gdi:
        return "gdi";
    }
    LOG_ERROR() << "Window capture: unknown method " << static_cast<int>(method);
    return window_capture_method_name(kDefaultWindowCaptureMethod);
}

inline std::optional<WindowCaptureMethod> parse_window_capture_method(
    std::string_view name)
{
    for (const auto method : { WindowCaptureMethod::Wgc, WindowCaptureMethod::Gdi }) {
        if (name == window_capture_method_name(method)) {
            return method;
        }
    }
    return std::nullopt;
}

struct DesktopCaptureSource {
    int64_t id = 0;
    std::string title;
};

struct CaptureSelection {
    DesktopCaptureKind kind = DesktopCaptureKind::Screen;
    int64_t id = 0;
};

struct DesktopCaptureTarget {
    CaptureSelection selection;
    std::string title;
};

struct DesktopCaptureThumbnail {
    std::vector<uint8_t> rgba;
    int width = 0;
    int height = 0;
};

struct ScreenSessionConfig {
    size_t remote_stream_slots = stream_defaults::kScreenReceiveSlots;
    bool sharing_enabled = false;
    bool system_audio_enabled = false;
    int max_video_bitrate_bps = stream_defaults::kScreenVideoBitrateBps;
    std::vector<handlers::IceServer> ice_servers { };
};

struct ScreenSessionCallbacks {
    std::function<void(std::string sdp)> on_offer;
    std::function<void(std::string candidate, std::string mid)> on_candidate;
    std::function<void(std::string mid, bool video)> on_remote_track;
    std::function<void(std::string_view mid, DecodedVideoFrameView frame)>
        on_remote_video;
    std::function<void(std::string_view mid, DecodedAudioFrameView frame)>
        on_remote_audio;
    std::function<void(MediaConnectionState)> on_state;
    std::function<void(std::string message)> on_error;
};

class ScreenSession final {
public:
    ScreenSession(WebRtcRuntime& runtime,
        ScreenSessionConfig config,
        ScreenSessionCallbacks callbacks,
        const ScreenCapture& capture);
    ~ScreenSession();

    ScreenSession(const ScreenSession&) = delete;
    ScreenSession& operator=(const ScreenSession&) = delete;

    bool start();
    void close() noexcept;
    void apply_answer(std::string_view sdp);
    void add_remote_candidate(std::string_view candidate, std::string_view mid);

    void set_sharing_enabled(bool enabled);
    void set_system_audio_enabled(bool enabled);
    bool set_remote_audio_enabled(std::string_view mid, bool enabled);
    bool set_remote_audio_volume(std::string_view mid, double volume);
    bool get_stats(std::function<void(SessionStats)> callback);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}

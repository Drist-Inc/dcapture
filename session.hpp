#pragma once

#include "config.hpp"
#include "media/stats.hpp"
#include "media/types.hpp"
#include "utils/log.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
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
    bool local_preview_enabled = false;
    int max_video_bitrate_bps = stream_defaults::kScreenVideoBitrateBps;
    int start_video_bitrate_bps = stream_defaults::kScreenStartBitrateBps;
    int max_system_audio_bitrate_bps = stream_defaults::kSystemAudioBitrateBps;
    std::vector<IceServerConfig> ice_servers { };
};

struct ScreenSessionCallbacks {
    std::function<void(std::string sdp)> on_offer;
    std::function<void(std::string candidate, std::string mid)> on_candidate;
    std::function<void(std::string mid,
        std::string track_id,
        bool video)>
        on_remote_track;
    std::function<void(std::string_view mid, DecodedVideoFrameView frame)>
        on_remote_video;
    std::function<void(DecodedVideoFrameView frame)> on_local_video;
    std::function<void(std::string_view mid, DecodedAudioFrameView frame)>
        on_remote_audio;
    std::function<void(MediaConnectionState)> on_state;
    std::function<void(std::string message)> on_error;
    std::function<void()> on_capture_ended;
    std::function<void(bool paused)> on_capture_paused;
};

class ScreenSession final {
public:
    ScreenSession(WebRtcRuntime& runtime,
        ScreenSessionConfig config,
        ScreenSessionCallbacks callbacks,
        const ScreenCapture* capture = nullptr);
    ~ScreenSession();

    ScreenSession(const ScreenSession&) = delete;
    ScreenSession& operator=(const ScreenSession&) = delete;
    ScreenSession(ScreenSession&&) noexcept;
    ScreenSession& operator=(ScreenSession&&) noexcept;

    bool start();
    void close() noexcept;
    void apply_answer(std::string_view sdp);
    void add_remote_candidate(std::string_view candidate, std::string_view mid);

    void set_sharing_enabled(bool enabled);
    void set_system_audio_enabled(bool enabled);
    void set_local_preview_enabled(bool enabled);
    [[nodiscard]] bool sharing_enabled() const noexcept;
    [[nodiscard]] size_t remote_stream_slots() const noexcept;
    bool set_remote_audio_enabled(std::string_view mid, bool enabled);
    bool set_remote_audio_volume(std::string_view mid, double volume);
    bool get_stats(std::function<void(SessionStats)> callback);

    [[nodiscard]] bool submit_bgra_frame(std::span<const uint8_t> bgra,
        int width,
        int height,
        int stride,
        int64_t timestamp_us);

    [[nodiscard]] static bool desktop_portal_available();
    [[nodiscard]] static std::vector<DesktopCaptureSource>
    list_desktop_sources(DesktopCaptureKind kind);
    [[nodiscard]] static DesktopCaptureThumbnail grab_desktop_thumbnail(
        DesktopCaptureKind kind,
        int64_t source_id,
        int max_width,
        int max_height);
    [[nodiscard]] bool start_desktop_capture(DesktopCaptureKind kind,
        int64_t source_id,
        int max_fps = 30,
        int max_width = 0,
        int max_height = 0,
        WindowCaptureMethod window_method = kDefaultWindowCaptureMethod);
    void stop_desktop_capture() noexcept;
    [[nodiscard]] bool desktop_capture_failed() const noexcept;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}

#pragma once

#include "media/audio/system/capture.hpp"
#include "media/video/screen/capture.hpp"
#include "media/video/screen/session.hpp"
#include "media/video/screen/sharing_state.hpp"
#include "media/video/start_requests.hpp"
#include "utils/delayed_worker.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <variant>
#include <vector>

namespace driscord::media {

class WebRtcRuntime;

inline constexpr int kDefaultScreenFps = 60;

struct SharingRequest {
    CaptureSelection selection;
    int max_width = 0;
    int max_height = 0;
    int fps = 0;
    bool share_audio = false;
    std::string audio_target;
};

struct SharingStartFinished {
    uint64_t request = 0;
    StartResult result = StartResult::Failed;
};

struct CaptureTargetsListed {
    std::vector<DesktopCaptureTarget> video;
    std::vector<AudioCaptureTarget> audio;
};

struct CaptureThumbnailGrabbed {
    CaptureSelection selection;
    DesktopCaptureThumbnail thumbnail;
};

struct SharingChanged {
    SharingState::State state = SharingState::State::Off;
};

using SharingEvent = std::variant<SharingStartFinished, CaptureTargetsListed, CaptureThumbnailGrabbed, SharingChanged>;

class ScreenSharing final {
public:
    using EventCallback = std::function<void(const SharingEvent&)>;

    struct Callbacks {
        std::function<void(const DecodedVideoFrameView&)> on_local_frame;
        std::function<void()> on_local_frame_removed;
        EventCallback on_event;
    };
    struct Hooks {
        std::function<bool()> ready;
        std::function<void()> on_changed;
    };
    using Outgoing = SharingState::Outgoing;

    ScreenSharing(WebRtcRuntime& runtime, Callbacks callbacks, Hooks hooks);
    ~ScreenSharing();

    ScreenSharing(const ScreenSharing&) = delete;
    ScreenSharing& operator=(const ScreenSharing&) = delete;

    void shutdown();

    uint64_t request_start(SharingRequest request);
    void request_stop();
    void set_local_preview_enabled(bool enabled);
    void refresh_targets(int thumbnail_width = 0, int thumbnail_height = 0);
    void request_thumbnail(CaptureSelection selection, int max_width, int max_height);

    [[nodiscard]] bool active() const;
    [[nodiscard]] bool paused() const;
    [[nodiscard]] WindowCaptureMethod window_capture_method() const;
    void set_window_capture_method(WindowCaptureMethod method);
    [[nodiscard]] int default_fps() const;
    void set_default_fps(int fps);

    [[nodiscard]] Outgoing outgoing() const;
    [[nodiscard]] const ScreenCapture& capture() const { return capture_; }

private:
    void answer_start(uint64_t request, const SharingRequest& sharing);
    [[nodiscard]] StartResult start(const SharingRequest& request);
    void stop();
    void stop_after_capture_ended();
    void answer_thumbnail(CaptureSelection selection, int max_width, int max_height, uint64_t asked_after);
    void emit_locked(SharingEvent event);
    void submit_system_audio(const float* samples, size_t frames, size_t channels);

    WebRtcRuntime& runtime_;
    const Callbacks callbacks_;
    const Hooks hooks_;

    mutable std::mutex mutex_;
    StartRequests requests_;
    SharingState state_;
    std::unique_ptr<SystemAudioCapture> system_audio_;
    WindowCaptureMethod window_capture_method_ = kDefaultWindowCaptureMethod;
    int default_fps_ = kDefaultScreenFps;
    bool preview_enabled_ = false;
    SystemAudioFramer framer_;
    std::atomic<uint64_t> refused_audio_frames_ { 0 };
    utils::DelayedWorker worker_;
    ScreenCapture capture_;
};

}

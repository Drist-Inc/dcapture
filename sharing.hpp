#pragma once
#include "media/media_config.hpp"
#include "media/types.hpp"

#include "media/audio/system/capture.hpp"
#include "media/video/screen/capture.hpp"
#include "media/video/screen/sharing_state.hpp"
#include "media/video/start_requests.hpp"
#include "utils/delayed_worker.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace driscord::media {

    class WebRtcRuntime;

    enum class ShareAudio
    {
        Source,
        Off,
        Target,
    };

    struct SharingRequest {
        CaptureSelection selection;
        int max_width = 0;
        int max_height = 0;
        int fps = 0;
        ShareAudio audio = ShareAudio::Off;
        AudioCaptureTarget audio_target;
    };

    SharingRequest limited_sharing_request(SharingRequest request, int max_height, int max_fps);

    class ScreenSharing final {
    public:
        struct Callbacks {
            std::function<bool()> ready;
            std::function<void(const VideoFrameView&)> on_local_frame;
            std::function<void()> on_local_frame_removed;
            std::function<void(uint64_t, StartResult)> on_start_finished;
            std::function<void(std::vector<DesktopCaptureTarget>, std::vector<AudioCaptureTarget>)> on_targets_listed;
            std::function<void(CaptureSelection, DesktopCaptureThumbnail)> on_thumbnail;
            std::function<void(SharingState::State)> on_changed;
        };
        using Outgoing = SharingState::Outgoing;

        ScreenSharing(WebRtcRuntime& runtime, Callbacks callbacks);
        ~ScreenSharing();

        ScreenSharing(const ScreenSharing&) = delete;
        ScreenSharing& operator=(const ScreenSharing&) = delete;

        void shutdown();

        uint64_t request_start(SharingRequest request);
        uint64_t request_update(SharingRequest request);
        void request_stop();
        void set_local_preview_enabled(bool enabled, bool full_resolution = false);
        void set_local_preview_fps(int fps);
        void set_remote_preview_enabled(bool enabled);
        void refresh_targets(int thumbnail_width = 0, int thumbnail_height = 0);
        void request_thumbnail(CaptureSelection selection, int max_width, int max_height);

        [[nodiscard]] bool active() const;
        [[nodiscard]] bool paused() const;
        [[nodiscard]] bool local_preview_enabled() const;
        [[nodiscard]] std::optional<CaptureSelection> selection() const;
        [[nodiscard]] std::optional<SharingRequest> active_request() const;
        [[nodiscard]] WindowCaptureMethod window_capture_method() const;
        void set_window_capture_method(WindowCaptureMethod method);
        [[nodiscard]] int default_fps() const;
        void set_default_fps(int fps);
        void set_limits(int max_height, int max_fps);

        [[nodiscard]] Outgoing outgoing() const;
        [[nodiscard]] const ScreenCapture& capture() const;

    private:
        void answer_start(uint64_t request, const SharingRequest& sharing, bool update);
        [[nodiscard]] StartResult start(uint64_t id, const SharingRequest& request, bool update);
        void notify_changed(SharingState::State state);
        void stop();
        void stop_after_capture_ended();
        void answer_thumbnail(CaptureSelection selection,
                              int max_width,
                              int max_height,
                              uint64_t asked_after,
                              uint64_t generation);

        WebRtcRuntime& runtime_;
        const Callbacks callbacks_;

        mutable std::mutex mutex_;
        StartRequests requests_;
        uint64_t stop_request_ = 0;
        uint64_t targets_generation_ = 0;
        SharingState state_;
        std::optional<SharingRequest> active_request_;
        std::optional<AudioCaptureTarget> audio_target_;
        std::atomic<uint64_t> audio_request_{0};
        std::unique_ptr<SystemAudioCapture> system_audio_;
        WindowCaptureMethod window_capture_method_ = kDefaultWindowCaptureMethod;
        WindowCaptureMethod active_window_capture_method_ = kDefaultWindowCaptureMethod;
        int max_height_ = 0;
        int max_fps_ = 0;
        int default_fps_ = kDefaultScreenFps;
        bool preview_enabled_ = false;
        bool remote_preview_enabled_ = false;
        utils::DelayedWorker worker_;
        ScreenCapture capture_;
    };

} // namespace driscord::media

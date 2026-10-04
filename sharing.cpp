#include "media/video/screen/sharing.hpp"

#include "media/runtime.hpp"
#include "utils/log.hpp"

#include <span>
#include <utility>

namespace driscord::media {

ScreenSharing::ScreenSharing(WebRtcRuntime& runtime, Callbacks callbacks, Hooks hooks)
    : runtime_(runtime)
    , callbacks_(std::move(callbacks))
    , hooks_(std::move(hooks))
    , capture_(runtime,
          ScreenCaptureCallbacks {
              .on_ended =
                  [this] {
                      worker_.schedule([this] { stop_after_capture_ended(); });
                  },
              .on_paused =
                  [this](bool paused) {
                      std::scoped_lock lock(mutex_);
                      if (state_.follow_capture(paused)) {
                          emit_locked(SharingChanged { state_.state() });
                      }
                  },
              .on_error = [](std::string message) { LOG_ERROR() << "Screen capture: " << message; },
              .on_preview =
                  [this](DecodedVideoFrameView frame) {
                      if (!callbacks_.on_local_frame) {
                          return;
                      }
                      {
                          // A frame still on its way when the share ended.
                          std::scoped_lock lock(mutex_);
                          if (!state_.active() || !preview_enabled_) {
                              return;
                          }
                      }
                      callbacks_.on_local_frame(frame);
                  },
          })
{
}

ScreenSharing::~ScreenSharing()
{
    shutdown();
}

void ScreenSharing::shutdown()
{
    worker_.stop();
    std::unique_ptr<SystemAudioCapture> system_audio;
    {
        std::scoped_lock lock(mutex_);
        system_audio = std::move(system_audio_);
        (void)state_.stop();
    }
    capture_.stop();
    if (system_audio) {
        system_audio->stop();
    }
}

uint64_t ScreenSharing::request_start(SharingRequest request)
{
    std::scoped_lock lock(mutex_);
    const auto id = requests_.request();
    worker_.schedule([this, id, request = std::move(request)] { answer_start(id, request); });
    return id;
}

void ScreenSharing::request_stop()
{
    std::scoped_lock lock(mutex_);
    (void)requests_.request();
    worker_.schedule([this] { stop(); });
}

void ScreenSharing::set_local_preview_enabled(bool enabled)
{
    worker_.schedule([this, enabled] {
        bool sharing = false;
        {
            std::scoped_lock lock(mutex_);
            if (preview_enabled_ == enabled) {
                return;
            }
            preview_enabled_ = enabled;
            sharing = state_.active();
        }
        capture_.set_preview_enabled(enabled);
        if (!enabled && sharing && callbacks_.on_local_frame_removed) {
            callbacks_.on_local_frame_removed();
        }
    });
}

void ScreenSharing::refresh_targets(int thumbnail_width, int thumbnail_height)
{
    worker_.schedule([this, thumbnail_width, thumbnail_height] {
        CaptureTargetsListed listed;
        const auto list = [&listed](DesktopCaptureKind kind) {
            for (auto& source : ScreenSession::list_desktop_sources(kind)) {
                listed.video.push_back({
                    .selection = { .kind = kind, .id = source.id },
                    .title = std::move(source.title),
                });
            }
        };
        if (ScreenSession::desktop_portal_available()) {
            list(DesktopCaptureKind::Portal);
        } else {
            list(DesktopCaptureKind::Screen);
            list(DesktopCaptureKind::Window);
        }
        listed.audio = SystemAudioCapture::list_sinks();
        std::vector<CaptureSelection> pictured;
        if (thumbnail_width > 0 && thumbnail_height > 0) {
            for (const auto& target : listed.video) {
                // The portal's picker has no picture before it is chosen.
                if (target.selection.kind != DesktopCaptureKind::Portal) {
                    pictured.push_back(target.selection);
                }
            }
        }
        std::scoped_lock lock(mutex_);
        emit_locked(std::move(listed));
        for (const auto& selection : pictured) {
            worker_.schedule([this, selection, thumbnail_width, thumbnail_height, asked_after = requests_.latest()] {
                answer_thumbnail(selection, thumbnail_width, thumbnail_height, asked_after);
            });
        }
    });
}

void ScreenSharing::request_thumbnail(CaptureSelection selection, int max_width, int max_height)
{
    std::scoped_lock lock(mutex_);
    worker_.schedule([this, selection, max_width, max_height, asked_after = requests_.latest()] {
        answer_thumbnail(selection, max_width, max_height, asked_after);
    });
}

void ScreenSharing::answer_thumbnail(CaptureSelection selection, int max_width, int max_height, uint64_t asked_after)
{
    bool overtaken = false;
    {
        std::scoped_lock lock(mutex_);
        overtaken = requests_.latest() != asked_after;
    }
    CaptureThumbnailGrabbed grabbed { .selection = selection, .thumbnail = { } };
    if (!overtaken) {
        grabbed.thumbnail
            = ScreenSession::grab_desktop_thumbnail(selection.kind, selection.id, max_width, max_height);
    }
    std::scoped_lock lock(mutex_);
    emit_locked(std::move(grabbed));
}

void ScreenSharing::answer_start(uint64_t request, const SharingRequest& sharing)
{
    bool overtaken = false;
    {
        std::scoped_lock lock(mutex_);
        overtaken = requests_.overtaken(request);
    }
    const auto result = overtaken ? StartResult::Overtaken : start(sharing);
    if (result != StartResult::Started) {
        LOG_INFO() << "Screen share: start " << request << " " << to_string(result);
    }
    std::scoped_lock lock(mutex_);
    emit_locked(SharingStartFinished { .request = request, .result = result });
}

StartResult ScreenSharing::start(const SharingRequest& request)
{
    WindowCaptureMethod method = kDefaultWindowCaptureMethod;
    {
        std::scoped_lock lock(mutex_);
        if (state_.active()) {
            LOG_WARNING() << "Screen share: asked to start while one is on";
            return StartResult::Failed;
        }
        method = window_capture_method_;
    }
    if (!hooks_.ready || !hooks_.ready()) {
        return StartResult::NoSession;
    }
    if (!capture_.start(request.selection.kind, request.selection.id, request.fps,
            request.max_width, request.max_height, method)) {
        return StartResult::Failed;
    }
    std::unique_ptr<SystemAudioCapture> system_audio;
    if (request.share_audio) {
        system_audio = SystemAudioCapture::create();
        if (!system_audio
            || !system_audio->start(request.audio_target,
                [this](const float* samples, size_t frames, size_t channels) {
                    submit_system_audio(samples, frames, channels);
                })) {
            capture_.stop();
            return StartResult::Failed;
        }
    }
    {
        // Under the lock: a pause the capture reports meanwhile finds the
        // share on, or was reported before the capture's state is read.
        std::scoped_lock lock(mutex_);
        system_audio_ = std::move(system_audio);
        state_.start(request.share_audio, capture_.paused());
        emit_locked(SharingChanged { state_.state() });
    }
    // The connections send it before the application hears.
    if (hooks_.on_changed) {
        hooks_.on_changed();
    }
    return StartResult::Started;
}

void ScreenSharing::stop()
{
    std::unique_ptr<SystemAudioCapture> system_audio;
    bool was_sharing = false;
    bool preview = false;
    {
        std::scoped_lock lock(mutex_);
        system_audio = std::move(system_audio_);
        was_sharing = state_.stop();
        preview = preview_enabled_;
        if (was_sharing) {
            emit_locked(SharingChanged { state_.state() });
        }
    }
    capture_.stop();
    if (system_audio) {
        system_audio->stop();
    }
    framer_.reset();
    if (const auto refused = refused_audio_frames_.exchange(0); refused > 0) {
        LOG_WARNING() << "Screen share: " << refused
                      << " system audio frames of 10 ms were refused and dropped";
    }
    if (!was_sharing) {
        return;
    }
    if (hooks_.on_changed) {
        hooks_.on_changed();
    }
    if (preview && callbacks_.on_local_frame_removed) {
        callbacks_.on_local_frame_removed();
    }
}

bool ScreenSharing::active() const
{
    std::scoped_lock lock(mutex_);
    return state_.active();
}

bool ScreenSharing::paused() const
{
    std::scoped_lock lock(mutex_);
    return state_.paused();
}

WindowCaptureMethod ScreenSharing::window_capture_method() const
{
    std::scoped_lock lock(mutex_);
    return window_capture_method_;
}

void ScreenSharing::set_window_capture_method(WindowCaptureMethod method)
{
    std::scoped_lock lock(mutex_);
    window_capture_method_ = method;
}

int ScreenSharing::default_fps() const
{
    std::scoped_lock lock(mutex_);
    return default_fps_;
}

void ScreenSharing::set_default_fps(int fps)
{
    std::scoped_lock lock(mutex_);
    default_fps_ = fps;
}

ScreenSharing::Outgoing ScreenSharing::outgoing() const
{
    std::scoped_lock lock(mutex_);
    return state_.outgoing();
}

void ScreenSharing::stop_after_capture_ended()
{
    {
        std::scoped_lock lock(mutex_);
        if (!state_.active()) {
            return;
        }
    }
    // A share started after the failure runs a capture that has not
    // failed; leave that one alone.
    if (!capture_.failed()) {
        return;
    }
    LOG_WARNING() << "Desktop capture ended; stopping the screen share";
    stop();
}

void ScreenSharing::emit_locked(SharingEvent event)
{
    if (!callbacks_.on_event) {
        return;
    }
    worker_.schedule([this, event = std::move(event)] { callbacks_.on_event(event); });
}

void ScreenSharing::submit_system_audio(const float* samples, size_t frames, size_t channels)
{
    framer_.push(samples, frames, channels, [this](std::span<const int16_t> frame) {
        if (!runtime_.submit_recorded_audio_10ms(frame)
            && refused_audio_frames_.fetch_add(1) == 0) {
            LOG_WARNING() << "Screen share: the screen runtime refused a system audio "
                             "frame; refused frames are dropped and counted until "
                             "the share stops";
        }
    });
}

}

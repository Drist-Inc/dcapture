#include "media/video/screen/sharing.hpp"

#include "media/runtime.hpp"
#include "utils/log.hpp"

#include <span>
#include <utility>

namespace driscord::media {

    ScreenSharing::ScreenSharing(WebRtcRuntime& runtime, Callbacks callbacks)
        : callbacks_(std::move(callbacks))
        , capture_(runtime,
                   ScreenCaptureCallbacks{
                       .on_ended = [this] { worker_.schedule([this] { stop_after_capture_ended(); }); },
                       .on_paused =
                           [this](bool paused) {
                               worker_.schedule([this, paused] {
                                   if (paused != capture_.paused()) {
                                       return;
                                   }
                                   std::scoped_lock lock(mutex_);
                                   if (state_.follow_capture(paused)) {
                                       worker_.schedule([this, state = state_.state()] {
                                           if (callbacks_.on_changed) {
                                               callbacks_.on_changed(state);
                                           }
                                       });
                                   }
                               });
                           },
                       .on_error = [](std::string message) { LOG_ERROR() << "Screen capture: " << message; },
                       .on_preview =
                           [this](BgraVideoFrameView frame) {
                               if (!callbacks_.on_local_frame) {
                                   return;
                               }
                               {
                                   std::scoped_lock lock(mutex_);
                                   if (!state_.active() || (!preview_enabled_ && !remote_preview_enabled_)) {
                                       return;
                                   }
                               }
                               callbacks_.on_local_frame(frame);
                           },
                   }) {}

    ScreenSharing::~ScreenSharing() { shutdown(); }

    void ScreenSharing::shutdown() {
        worker_.stop();
        std::unique_ptr<SystemAudioCapture> system_audio;
        {
            std::scoped_lock lock(mutex_);
            system_audio = std::move(system_audio_);
            (void) state_.stop();
        }
        capture_.stop();
        if (system_audio) {
            system_audio->stop();
        }
    }

    uint64_t ScreenSharing::request_start(SharingRequest request) {
        std::scoped_lock lock(mutex_);
        const auto id = requests_.request();
        worker_.schedule([this, id, request = std::move(request)] { answer_start(id, request); });
        return id;
    }

    void ScreenSharing::request_stop() {
        std::scoped_lock lock(mutex_);
        (void) requests_.request();
        worker_.schedule([this] { stop(); });
    }

    void ScreenSharing::set_local_preview_enabled(bool enabled, bool full_resolution) {
        worker_.schedule([this, enabled, full_resolution] {
            {
                std::scoped_lock lock(mutex_);
                if (!enabled && !preview_enabled_) {
                    return;
                }
                preview_enabled_ = enabled;
            }
            capture_.set_preview_enabled(enabled, full_resolution);
        });
    }

    void ScreenSharing::set_remote_preview_enabled(bool enabled) {
        worker_.schedule([this, enabled] {
            {
                std::scoped_lock lock(mutex_);
                if (remote_preview_enabled_ == enabled)
                    return;
                remote_preview_enabled_ = enabled;
            }
            capture_.set_remote_preview_enabled(enabled);
        });
    }

    void ScreenSharing::refresh_targets(int thumbnail_width, int thumbnail_height) {
        std::scoped_lock lock(mutex_);
        worker_.schedule([this,
                          thumbnail_width,
                          thumbnail_height,
                          generation = ++targets_generation_,
                          asked_after = requests_.latest()] {
            {
                std::scoped_lock lock(mutex_);
                if (targets_generation_ != generation)
                    return;
            }
            std::vector<DesktopCaptureTarget> video;
            const auto list = [&video](DesktopCaptureKind kind) {
                for (auto& source : ScreenCapture::sources(kind)) {
                    video.push_back({
                        .selection = {.kind = kind, .id = source.id},
                        .title = std::move(source.title),
                    });
                }
            };
            if (ScreenCapture::portal_available()) {
                list(DesktopCaptureKind::Portal);
            } else {
                list(DesktopCaptureKind::Screen);
                list(DesktopCaptureKind::Window);
            }
            auto audio = SystemAudioCapture::list_sinks();
            std::vector<CaptureSelection> pictured;
            if (thumbnail_width > 0 && thumbnail_height > 0) {
                for (const auto& target : video) {
                    if (target.selection.kind != DesktopCaptureKind::Portal) {
                        pictured.push_back(target.selection);
                    }
                }
            }
            {
                std::scoped_lock lock(mutex_);
                if (targets_generation_ != generation)
                    return;
            }
            if (callbacks_.on_targets_listed)
                callbacks_.on_targets_listed(std::move(video), std::move(audio));
            for (const auto& selection : pictured) {
                worker_.schedule([this, selection, thumbnail_width, thumbnail_height, asked_after, generation] {
                    answer_thumbnail(selection, thumbnail_width, thumbnail_height, asked_after, generation);
                });
            }
        });
    }

    void ScreenSharing::request_thumbnail(CaptureSelection selection, int max_width, int max_height) {
        std::scoped_lock lock(mutex_);
        worker_.schedule([this,
                          selection,
                          max_width,
                          max_height,
                          asked_after = requests_.latest(),
                          generation = targets_generation_] {
            answer_thumbnail(selection, max_width, max_height, asked_after, generation);
        });
    }

    void ScreenSharing::answer_thumbnail(CaptureSelection selection,
                                         int max_width,
                                         int max_height,
                                         uint64_t asked_after,
                                         uint64_t generation) {
        {
            std::scoped_lock lock(mutex_);
            if (requests_.latest() != asked_after || targets_generation_ != generation)
                return;
        }
        auto thumbnail = ScreenCapture::thumbnail(selection.kind, selection.id, max_width, max_height);
        {
            std::scoped_lock lock(mutex_);
            if (requests_.latest() != asked_after || targets_generation_ != generation)
                return;
        }
        // Deliver before the next capture, which may be slow or unavailable.
        if (callbacks_.on_thumbnail)
            callbacks_.on_thumbnail(selection, std::move(thumbnail));
    }

    void ScreenSharing::answer_start(uint64_t request, const SharingRequest& sharing) {
        bool overtaken = false;
        {
            std::scoped_lock lock(mutex_);
            overtaken = requests_.overtaken(request);
        }
        const auto result = overtaken ? StartResult::Overtaken : start(request, sharing);
        if (result != StartResult::Started) {
            LOG_INFO() << "Screen share: start " << request << " " << to_string(result);
        }
        std::scoped_lock lock(mutex_);
        worker_.schedule([this, request, result] {
            if (callbacks_.on_start_finished) {
                callbacks_.on_start_finished(request, result);
            }
        });
    }

    StartResult ScreenSharing::start(uint64_t id, const SharingRequest& request) {
        WindowCaptureMethod method = kDefaultWindowCaptureMethod;
        {
            std::scoped_lock lock(mutex_);
            if (state_.active()) {
                LOG_WARNING() << "Screen share: asked to start while one is on";
                return StartResult::Failed;
            }
            method = window_capture_method_;
        }
        const bool ready = callbacks_.ready && callbacks_.ready();
        {
            std::scoped_lock lock(mutex_);
            if (requests_.overtaken(id)) {
                return StartResult::Overtaken;
            }
        }
        if (!ready) {
            return StartResult::NoSession;
        }
        if (!capture_.start(request.selection.kind,
                            request.selection.id,
                            request.fps,
                            request.max_width,
                            request.max_height,
                            method)) {
            return StartResult::Failed;
        }
        std::unique_ptr<SystemAudioCapture> system_audio;
        if (request.share_audio) {
            system_audio = SystemAudioCapture::create();
            if (!system_audio || !system_audio->start(request.audio_target,
                                                      [this](const float* samples, size_t frames, size_t channels) {
                                                          submit_system_audio(samples, frames, channels);
                                                      })) {
                capture_.stop();
                return StartResult::Failed;
            }
        }
        bool overtaken = false;
        {
            std::scoped_lock lock(mutex_);
            overtaken = requests_.overtaken(id);
            if (!overtaken) {
                system_audio_ = std::move(system_audio);
                state_.start(request.share_audio, capture_.paused());
                selection_ = request.selection;
                worker_.schedule([this, state = state_.state()] {
                    if (callbacks_.on_changed) {
                        callbacks_.on_changed(state);
                    }
                });
            }
        }
        if (overtaken) {
            capture_.stop();
            if (system_audio) {
                system_audio->stop();
            }
            framer_.reset();
            return StartResult::Overtaken;
        }
        if (callbacks_.on_publication_changed) {
            callbacks_.on_publication_changed();
        }
        return StartResult::Started;
    }

    void ScreenSharing::stop() {
        std::unique_ptr<SystemAudioCapture> system_audio;
        bool was_sharing = false;
        {
            std::scoped_lock lock(mutex_);
            system_audio = std::move(system_audio_);
            was_sharing = state_.stop();
            if (was_sharing) {
                worker_.schedule([this, state = state_.state()] {
                    if (callbacks_.on_changed) {
                        callbacks_.on_changed(state);
                    }
                });
            }
        }
        capture_.stop();
        if (system_audio) {
            system_audio->stop();
        }
        framer_.reset();
        if (!was_sharing) {
            return;
        }
        if (callbacks_.on_publication_changed) {
            callbacks_.on_publication_changed();
        }
        if (callbacks_.on_local_frame_removed) {
            callbacks_.on_local_frame_removed();
        }
    }

    bool ScreenSharing::local_preview_enabled() const {
        std::scoped_lock lock(mutex_);
        return preview_enabled_;
    }

    bool ScreenSharing::active() const {
        std::scoped_lock lock(mutex_);
        return state_.active();
    }

    bool ScreenSharing::paused() const {
        std::scoped_lock lock(mutex_);
        return state_.paused();
    }

    std::optional<CaptureSelection> ScreenSharing::selection() const {
        std::scoped_lock lock(mutex_);
        return state_.active() ? std::optional{selection_} : std::nullopt;
    }

    WindowCaptureMethod ScreenSharing::window_capture_method() const {
        std::scoped_lock lock(mutex_);
        return window_capture_method_;
    }

    void ScreenSharing::set_window_capture_method(WindowCaptureMethod method) {
        std::scoped_lock lock(mutex_);
        window_capture_method_ = method;
    }

    int ScreenSharing::default_fps() const {
        std::scoped_lock lock(mutex_);
        return default_fps_;
    }

    void ScreenSharing::set_default_fps(int fps) {
        std::scoped_lock lock(mutex_);
        default_fps_ = fps;
    }

    ScreenSharing::Outgoing ScreenSharing::outgoing() const {
        std::scoped_lock lock(mutex_);
        return state_.outgoing();
    }

    void ScreenSharing::stop_after_capture_ended() {
        {
            std::scoped_lock lock(mutex_);
            if (!state_.active()) {
                return;
            }
        }
        if (!capture_.failed()) {
            return;
        }
        LOG_WARNING() << "Desktop capture ended; stopping the screen share";
        stop();
    }

    void ScreenSharing::submit_system_audio(const float* samples, size_t frames, size_t channels) {
        framer_.push(samples, frames, channels, [this](std::span<const int16_t> frame) {
            if (callbacks_.on_system_audio) {
                callbacks_.on_system_audio(frame);
            }
        });
    }

    const ScreenCapture& ScreenSharing::capture() const { return capture_; }

} // namespace driscord::media

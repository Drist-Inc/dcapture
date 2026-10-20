#include "media/video/screen/sharing.hpp"

#include "media/runtime.hpp"
#include "utils/log.hpp"

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace driscord::media {

    namespace {
        std::optional<AudioCaptureTarget> source_audio(const CaptureSelection& selection) {
            switch (selection.kind) {
                case DesktopCaptureKind::Screen:
                    return AudioCaptureTarget{.scope = AudioCaptureScope::Everything};
                case DesktopCaptureKind::Window: {
                    const auto process = ScreenCapture::window_process(selection.id);
                    if (!process) {
                        LOG_WARNING() << "Screen share: the window's process is unknown, so its sound is not shared";
                        return std::nullopt;
                    }
                    return AudioCaptureTarget{.scope = AudioCaptureScope::Process, .id = std::to_string(*process)};
                }
                case DesktopCaptureKind::Portal:
                    LOG_INFO() << "Screen share: the portal does not say what it shares, so no sound follows it";
                    return std::nullopt;
            }
            LOG_ERROR() << "Screen share: unknown capture kind " << static_cast<int>(selection.kind);
            return std::nullopt;
        }

        std::optional<AudioCaptureTarget> requested_audio(const SharingRequest& request) {
            switch (request.audio) {
                case ShareAudio::Source:
                    return source_audio(request.selection);
                case ShareAudio::Off:
                    return std::nullopt;
                case ShareAudio::Target:
                    return request.audio_target;
            }
            LOG_ERROR() << "Screen share: unknown audio choice " << static_cast<int>(request.audio);
            return std::nullopt;
        }
    } // namespace

    ScreenSharing::ScreenSharing(WebRtcRuntime& runtime, Callbacks callbacks)
        : runtime_(runtime)
        , callbacks_(std::move(callbacks))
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
                           [this](VideoFrameView frame) {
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

    SharingRequest limited_sharing_request(SharingRequest request, int max_height, int max_fps) {
        if (max_height > 0 && (request.max_height <= 0 || request.max_height > max_height)) {
            const auto preset = std::ranges::find(stream_defaults::kScreenResolutions,
                                                  max_height,
                                                  &stream_defaults::ScreenResolution::height);
            if (preset != stream_defaults::kScreenResolutions.end()) {
                request.max_width = preset->width;
                request.max_height = preset->height;
            }
        }
        if (max_fps > 0 && request.fps > max_fps)
            request.fps = max_fps;
        return request;
    }

    void ScreenSharing::set_limits(int max_height, int max_fps) {
        std::scoped_lock lock(mutex_);
        max_height_ = max_height;
        max_fps_ = max_fps;
    }

    uint64_t ScreenSharing::request_start(SharingRequest request) {
        std::scoped_lock lock(mutex_);
        request = limited_sharing_request(std::move(request), max_height_, max_fps_);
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
            std::vector<AudioCaptureTarget> audio{{.scope = AudioCaptureScope::Everything}};
            for (auto& target : SystemAudioCapture::list_targets()) {
                audio.push_back(std::move(target));
            }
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
        if (const auto audio = requested_audio(request)) {
            system_audio = SystemAudioCapture::create();
            if (system_audio && !system_audio->start(audio->scope, audio->id, [this](std::span<const int16_t> frame) {
                    runtime_.submit_system_audio_10ms(frame);
                })) {
                LOG_WARNING() << "Screen share: the chosen sound cannot be captured, so the share goes without it";
                system_audio.reset();
            }
        }
        const bool with_audio = system_audio != nullptr;
        bool overtaken = false;
        {
            std::scoped_lock lock(mutex_);
            overtaken = requests_.overtaken(id);
            if (!overtaken) {
                system_audio_ = std::move(system_audio);
                state_.start(with_audio, capture_.paused());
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
            return StartResult::Overtaken;
        }
        return with_audio || request.audio == ShareAudio::Off ? StartResult::Started : StartResult::StartedWithoutAudio;
    }

    void ScreenSharing::stop() {
        std::unique_ptr<SystemAudioCapture> system_audio;
        bool was_sharing = false;
        {
            std::scoped_lock lock(mutex_);
            system_audio = std::move(system_audio_);
            was_sharing = state_.stop();
        }
        if (was_sharing && callbacks_.on_changed) {
            callbacks_.on_changed(SharingState::State::Off);
        }
        capture_.stop();
        if (system_audio) {
            system_audio->stop();
        }
        if (was_sharing && callbacks_.on_local_frame_removed) {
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

    const ScreenCapture& ScreenSharing::capture() const { return capture_; }

} // namespace driscord::media

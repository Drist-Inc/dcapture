#include "media/video/screen/sharing.hpp"

#include "media/runtime.hpp"
#include "utils/log.hpp"
#include "utils/metrics.hpp"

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

        bool same_audio(const std::optional<AudioCaptureTarget>& left, const std::optional<AudioCaptureTarget>& right) {
            return (!left && !right) || (left && right && left->scope == right->scope && left->id == right->id);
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
                                       worker_.schedule([this, state = state_.state()] { notify_changed(state); });
                                   }
                               });
                           },
                       .on_error = [](std::string message) { LOG_ERROR() << "Screen capture: " << message; },
                       .on_preview =
                           [this](PreviewMode mode, VideoFrameView frame) {
                               if (!callbacks_.on_preview) {
                                   return;
                               }
                               {
                                   std::scoped_lock lock(mutex_);
                                   const bool enabled =
                                       mode == PreviewMode::Remote ? remote_preview_enabled_ : preview_enabled_;
                                   if (!state_.active() || !enabled) {
                                       return;
                                   }
                               }
                               callbacks_.on_preview(mode, frame);
                           },
                   }) {
        LOG_INFO() << "Screen share event=created share_id=" << this << " capture_owner=" << &capture_;
    }

    ScreenSharing::~ScreenSharing() { shutdown(); }

    void ScreenSharing::shutdown() {
        const auto started = utils::MetricsClock::now();
        LOG_INFO() << "Screen share event=shutdown_begin share_id=" << this;
        worker_.stop();
        std::unique_ptr<SystemAudioCapture> system_audio;
        {
            std::scoped_lock lock(mutex_);
            system_audio = std::move(system_audio_);
            audio_request_ = 0;
            active_request_.reset();
            audio_target_.reset();
            (void) state_.stop();
        }
        capture_.stop();
        if (system_audio) {
            system_audio->stop();
        }
        LOG_INFO() << "Screen share event=shutdown_complete share_id=" << this << " duration_ms="
                   << std::chrono::duration<double, std::milli>(utils::MetricsClock::now() - started).count();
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
        worker_.schedule([this, id, request = std::move(request)] { answer_start(id, request, false); });
        return id;
    }

    uint64_t ScreenSharing::request_update(SharingRequest request) {
        std::scoped_lock lock(mutex_);
        request = limited_sharing_request(std::move(request), max_height_, max_fps_);
        const auto id = requests_.request();
        worker_.schedule([this, id, request = std::move(request)] { answer_start(id, request, true); });
        return id;
    }

    void ScreenSharing::request_stop() {
        std::scoped_lock lock(mutex_);
        stop_request_ = requests_.request();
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

    void ScreenSharing::set_local_preview_fps(int fps) {
        worker_.schedule([this, fps] { capture_.set_local_preview_fps(fps); });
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

    void ScreenSharing::answer_start(uint64_t request, const SharingRequest& sharing, bool update) {
        const auto started = utils::MetricsClock::now();
        LOG_INFO() << "Screen share event=" << (update ? "settings_begin" : "start_begin") << " share_id=" << this
                   << " request=" << request << " target_fps=" << sharing.fps << " max_width=" << sharing.max_width
                   << " max_height=" << sharing.max_height
                   << " capture_kind=" << static_cast<int>(sharing.selection.kind);
        bool overtaken = false;
        {
            std::scoped_lock lock(mutex_);
            overtaken = requests_.overtaken(request);
        }
        const auto result = overtaken ? StartResult::Overtaken : start(request, sharing, update);
        LOG_INFO() << "Screen share event=" << (update ? "settings_complete" : "start_complete") << " share_id=" << this
                   << " request=" << request << " result=" << to_string(result) << " duration_ms="
                   << std::chrono::duration<double, std::milli>(utils::MetricsClock::now() - started).count();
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

    StartResult ScreenSharing::start(uint64_t id, const SharingRequest& request, bool update) {
        WindowCaptureMethod method = kDefaultWindowCaptureMethod;
        WindowCaptureMethod previous_method = kDefaultWindowCaptureMethod;
        std::optional<SharingRequest> previous;
        std::optional<AudioCaptureTarget> previous_audio;
        {
            std::scoped_lock lock(mutex_);
            if (state_.active() != update) {
                return StartResult::Failed;
            }
            method = window_capture_method_;
            previous_method = active_window_capture_method_;
            previous = active_request_;
            previous_audio = audio_target_;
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
        const auto capture = [this](const SharingRequest& value, WindowCaptureMethod method) {
            return capture_
                .start(value.selection.kind, value.selection.id, value.fps, value.max_width, value.max_height, method);
        };
        const auto restore = [this, id, &capture, &previous, previous_method] {
            bool stopping = false;
            {
                std::scoped_lock lock(mutex_);
                stopping = stop_request_ > id;
            }
            if (stopping || !previous) {
                capture_.stop();
            } else if (!capture(*previous, previous_method)) {
                LOG_WARNING() << "Screen share: cannot restore the previous capture";
                stop();
            } else {
                std::scoped_lock lock(mutex_);
                state_.start(system_audio_ != nullptr, capture_.paused());
                worker_.schedule([this, state = state_.state()] { notify_changed(state); });
            }
        };
        if (!capture(request, method)) {
            restore();
            std::scoped_lock lock(mutex_);
            return requests_.overtaken(id) ? StartResult::Overtaken : StartResult::Failed;
        }
        bool overtaken = false;
        {
            std::scoped_lock lock(mutex_);
            overtaken = requests_.overtaken(id);
        }
        if (overtaken) {
            restore();
            return StartResult::Overtaken;
        }
        auto audio = requested_audio(request);
        const bool replace_audio = !same_audio(audio, previous_audio);
        bool own_audio_excluded = false;
        std::unique_ptr<SystemAudioCapture> system_audio;
        if (replace_audio && audio) {
            system_audio = SystemAudioCapture::create();
            if (system_audio &&
                !system_audio->start(audio->scope, audio->id, [this, id](std::span<const int16_t> frame) {
                    if (audio_request_.load() == id)
                        runtime_.submit_system_audio_10ms(frame);
                })) {
                own_audio_excluded = request.audio == ShareAudio::Source &&
                                     request.selection.kind == DesktopCaptureKind::Window &&
                                     system_audio->own_audio_excluded();
                if (!own_audio_excluded)
                    LOG_WARNING() << "Screen share: the chosen sound cannot be captured, so the share goes without it";
                system_audio.reset();
            }
            if (!system_audio)
                audio.reset();
        }
        const bool with_audio = audio.has_value();
        std::unique_ptr<SystemAudioCapture> previous_system_audio;
        {
            std::scoped_lock lock(mutex_);
            overtaken = requests_.overtaken(id);
            if (!overtaken) {
                if (replace_audio) {
                    audio_request_ = with_audio ? id : 0;
                    previous_system_audio = std::move(system_audio_);
                    system_audio_ = std::move(system_audio);
                }
                audio_target_ = std::move(audio);
                state_.start(with_audio, capture_.paused());
                active_request_ = request;
                active_window_capture_method_ = method;
                if (!with_audio) {
                    active_request_->audio = ShareAudio::Off;
                    active_request_->audio_target = {};
                }
                worker_.schedule([this, state = state_.state()] { notify_changed(state); });
            }
        }
        if (overtaken) {
            if (system_audio) {
                system_audio->stop();
            }
            restore();
            return StartResult::Overtaken;
        }
        if (previous_system_audio)
            previous_system_audio->stop();
        return with_audio || request.audio == ShareAudio::Off || own_audio_excluded ? StartResult::Started
                                                                                    : StartResult::StartedWithoutAudio;
    }

    void ScreenSharing::notify_changed(SharingState::State state) {
        {
            std::scoped_lock lock(mutex_);
            if (state_.state() != state)
                return;
        }
        LOG_INFO() << "Screen share event=state share_id=" << this << " active=" << (state != SharingState::State::Off)
                   << " paused=" << (state == SharingState::State::Paused);
        if (callbacks_.on_changed)
            callbacks_.on_changed(state);
    }

    void ScreenSharing::stop() {
        const auto started = utils::MetricsClock::now();
        LOG_INFO() << "Screen share event=stop_begin share_id=" << this;
        std::unique_ptr<SystemAudioCapture> system_audio;
        bool was_sharing = false;
        {
            std::scoped_lock lock(mutex_);
            system_audio = std::move(system_audio_);
            audio_request_ = 0;
            active_request_.reset();
            audio_target_.reset();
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
        LOG_INFO() << "Screen share event=stop_complete share_id=" << this << " was_sharing=" << was_sharing
                   << " duration_ms="
                   << std::chrono::duration<double, std::milli>(utils::MetricsClock::now() - started).count();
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
        return active_request_ ? std::optional{active_request_->selection} : std::nullopt;
    }

    std::optional<SharingRequest> ScreenSharing::active_request() const {
        std::scoped_lock lock(mutex_);
        return active_request_;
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

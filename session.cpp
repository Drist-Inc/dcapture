#include "media/video/screen/session.hpp"

#include "media/audio/playback/sinks.hpp"
#include "media/peer_connection.hpp"
#include "media/runtime.hpp"
#include "media/runtime_internal.hpp"
#include "media/stats_parse.hpp"
#include "media/video/screen/capture.hpp"
#include "media/video/screen/video_source.hpp"
#include "media/video/sinks.hpp"

#include "utils/log.hpp"

#include "api/make_ref_counted.h"
#include "api/media_stream_interface.h"
#include "api/peer_connection_interface.h"
#include "api/rtp_transceiver_interface.h"
#include "api/transport/bitrate_settings.h"
#include "api/video_track_source_proxy_factory.h"

#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace driscord::media {

struct ScreenSession::Impl final
    : std::enable_shared_from_this<Impl> {
    std::shared_ptr<WebRtcRuntime::Impl> runtime;
    const ScreenSessionConfig config;
    const ScreenSessionCallbacks callbacks;
    // A capture the call shares, which outlives this session; null when the
    // session captures on its own.
    const webrtc::scoped_refptr<detail::DesktopVideoSource> shared_source;
    const std::shared_ptr<detail::PeerConnectionCore> connection;

    mutable std::mutex mutex;
    webrtc::scoped_refptr<detail::DesktopVideoSource> video_source;
    webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface>
        proxied_video_source;
    webrtc::scoped_refptr<webrtc::VideoTrackInterface> video_track;
    webrtc::scoped_refptr<webrtc::AudioSourceInterface> audio_source;
    webrtc::scoped_refptr<webrtc::AudioTrackInterface> audio_track;
    std::shared_ptr<detail::RemoteVideoSinks> remote_video_sinks;
    std::shared_ptr<detail::RemoteAudioSinks> remote_audio_sinks;
    std::shared_ptr<detail::LocalVideoSink> local_preview_sink;
    bool desired_sharing_enabled;
    bool desired_system_audio_enabled;
    bool desired_local_preview_enabled;

    Impl(std::shared_ptr<WebRtcRuntime::Impl> runtime_value,
        ScreenSessionConfig config_value,
        ScreenSessionCallbacks callbacks_value,
        webrtc::scoped_refptr<detail::DesktopVideoSource> shared_source_value)
        : runtime(std::move(runtime_value))
        , config(config_value)
        , callbacks(std::move(callbacks_value))
        , shared_source(std::move(shared_source_value))
        // OnTrack runs on the signaling thread and stops once close() has
        // closed the PeerConnection, which ~Impl does; `this` outlives it.
        , connection(std::make_shared<detail::PeerConnectionCore>("screen",
              detail::PeerConnectionCore::Callbacks {
                  .on_offer = callbacks.on_offer,
                  .on_candidate = callbacks.on_candidate,
                  .on_state = callbacks.on_state,
                  .on_error = callbacks.on_error,
                  .on_track =
                      [this](webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>
                              transceiver) { on_track(std::move(transceiver)); },
              }))
        , desired_sharing_enabled(config.sharing_enabled)
        , desired_system_audio_enabled(config.system_audio_enabled)
        , desired_local_preview_enabled(config.local_preview_enabled)
    {
    }

    ~Impl() { close(); }

    void report_error(std::string message) const
    {
        connection->report_error(std::move(message));
    }

    bool start()
    {
        if (config.remote_stream_slots > stream_defaults::kMaxScreenReceiveSlots) {
            report_error("screen receive slot count exceeds the safety limit");
            return false;
        }
        if (config.max_video_bitrate_bps <= 0
            || config.max_video_bitrate_bps > stream_defaults::kMaxVideoBitrateBps) {
            report_error("screen video bitrate is outside the safety range");
            return false;
        }
        if (config.max_system_audio_bitrate_bps <= 0
            || config.max_system_audio_bitrate_bps > stream_defaults::kMaxOpusBitrateBps) {
            report_error("screen audio bitrate is outside the Opus range");
            return false;
        }
        if (!connection->begin_start()) {
            return connection->is_started();
        }
        bool sharing_enabled = false;
        bool system_audio_enabled = false;
        {
            std::scoped_lock lock(mutex);
            sharing_enabled = desired_sharing_enabled;
            system_audio_enabled = desired_system_audio_enabled;
        }
        if (!runtime || !runtime->factory) {
            report_error("Google WebRTC runtime is not ready");
            return false;
        }
        if (system_audio_enabled && !runtime->injected_pcm_source) {
            report_error("screen system audio requires an injected-audio runtime");
            return false;
        }

        auto new_pc = connection->create(*runtime->factory,
            runtime->signaling_thread.get(), runtime->current_ice_servers());
        if (!new_pc) {
            return false;
        }
        webrtc::BitrateSettings bitrate;
        bitrate.start_bitrate_bps = std::min(
            config.start_video_bitrate_bps, config.max_video_bitrate_bps);
        if (const auto error = new_pc->SetBitrate(bitrate); !error.ok()) {
            report_error(std::string("screen start bitrate rejected: ")
                + error.message());
        }

        const std::weak_ptr<Impl> weak = weak_from_this();
        auto new_video_source = shared_source
            ? shared_source
            : webrtc::make_ref_counted<detail::DesktopVideoSource>(
                  [weak](std::string message) {
                      if (auto self = weak.lock()) {
                          self->report_error(std::move(message));
                      }
                  },
                  [weak] {
                      if (auto self = weak.lock(); self && self->callbacks.on_capture_ended) {
                          self->callbacks.on_capture_ended();
                      }
                  },
                  [weak](bool paused) {
                      if (auto self = weak.lock(); self && self->callbacks.on_capture_paused) {
                          self->callbacks.on_capture_paused(paused);
                      }
                  });
        auto new_video_sinks = std::make_shared<detail::RemoteVideoSinks>(
            [weak](std::string_view mid, DecodedVideoFrameView frame) {
                if (auto self = weak.lock(); self && self->connection->is_started()
                    && self->callbacks.on_remote_video) {
                    self->callbacks.on_remote_video(mid, frame);
                }
            });
        auto new_audio_sinks = std::make_shared<detail::RemoteAudioSinks>(
            [weak](std::string_view mid, DecodedAudioFrameView frame) {
                if (auto self = weak.lock(); self && self->connection->is_started()
                    && self->callbacks.on_remote_audio) {
                    self->callbacks.on_remote_audio(mid, frame);
                }
            },
            runtime->signaling_thread.get());
        auto new_local_preview_sink = std::make_shared<detail::LocalVideoSink>(
            [weak](DecodedVideoFrameView frame) {
                if (auto self = weak.lock();
                    self && self->local_preview_wanted()
                    && self->callbacks.on_local_video) {
                    self->callbacks.on_local_video(frame);
                }
            });
        auto new_proxied_source = webrtc::CreateVideoTrackSourceProxy(
            runtime->signaling_thread.get(), runtime->worker_thread.get(),
            new_video_source.get());
        auto new_video_track = runtime->factory->CreateVideoTrack(
            new_proxied_source, "driscord-screen-video");
        if (!new_video_track) {
            report_error("screen video track creation failed");
            new_pc->Close();
            return false;
        }
        new_video_track->set_content_hint(
            webrtc::VideoTrackInterface::ContentHint::kDetailed);
        new_video_track->set_enabled(sharing_enabled);
        if (config.local_preview_enabled && callbacks.on_local_video) {
            (void)new_local_preview_sink->attach(new_video_track);
        }

        webrtc::AudioOptions audio_options;
        audio_options.echo_cancellation = false;
        audio_options.auto_gain_control = false;
        audio_options.noise_suppression = false;
        audio_options.highpass_filter = false;
        auto new_audio_source = runtime->factory->CreateAudioSource(audio_options);
        auto new_audio_track = runtime->factory->CreateAudioTrack(
            "driscord-system-audio", new_audio_source.get());
        if (!new_audio_source || !new_audio_track) {
            report_error("screen system-audio track creation failed");
            new_pc->Close();
            return false;
        }
        new_audio_track->set_enabled(system_audio_enabled);

        auto video_sender = detail::add_send_transceiver(*new_pc,
            new_video_track, "driscord-screen", config.max_video_bitrate_bps);
        if (!video_sender.ok()) {
            report_error(detail::rtc_error_message(
                "screen video transceiver creation failed",
                video_sender.error()));
            new_pc->Close();
            return false;
        }
        // VP8 falls into a drop loop on full-screen scrolling at 60 fps: each
        // delta frame after a rate-control drop is nearly intra-sized, which
        // forces the next drop (DRISCORD-31). AV1 and VP9 do not.
        static constexpr std::array<std::string_view, 3> kScreenCodecs {
            "AV1", "VP9", "VP8"
        };
        if (const auto preferred = detail::prefer_codecs(*video_sender.value(),
                runtime->factory
                    ->GetRtpSenderCapabilities(webrtc::MediaType::VIDEO)
                    .codecs,
                kScreenCodecs);
            !preferred.ok()) {
            LOG_WARNING() << detail::rtc_error_message(
                "screen video codec preference failed, keeping defaults",
                preferred);
        }
        auto audio_sender = detail::add_send_transceiver(*new_pc,
            new_audio_track, "driscord-screen",
            config.max_system_audio_bitrate_bps);
        if (!audio_sender.ok()) {
            report_error(detail::rtc_error_message(
                "screen audio transceiver creation failed",
                audio_sender.error()));
            new_pc->Close();
            return false;
        }

        webrtc::RtpTransceiverInit receive_init;
        receive_init.direction = webrtc::RtpTransceiverDirection::kRecvOnly;
        for (size_t i = 0; i < config.remote_stream_slots; ++i) {
            auto video_receiver = new_pc->AddTransceiver(
                webrtc::MediaType::VIDEO, receive_init);
            auto audio_receiver = new_pc->AddTransceiver(
                webrtc::MediaType::AUDIO, receive_init);
            if (!video_receiver.ok() || !audio_receiver.ok()) {
                report_error("screen receive-pair transceiver creation failed");
                new_pc->Close();
                return false;
            }
        }

        const bool adopted = connection->adopt(new_pc, [&] {
            std::scoped_lock lock(mutex);
            video_source = new_video_source;
            proxied_video_source = std::move(new_proxied_source);
            video_track = std::move(new_video_track);
            audio_source = std::move(new_audio_source);
            audio_track = std::move(new_audio_track);
            remote_video_sinks = std::move(new_video_sinks);
            remote_audio_sinks = std::move(new_audio_sinks);
            local_preview_sink = std::move(new_local_preview_sink);
        });
        if (!adopted) {
            if (!shared_source) {
                new_video_source->stop_capture();
            }
            new_pc->Close();
            return false;
        }
        connection->negotiate(new_pc);
        return true;
    }

    void close() noexcept
    {
        auto old_pc = connection->detach();
        webrtc::scoped_refptr<detail::DesktopVideoSource> old_source;
        std::shared_ptr<detail::RemoteVideoSinks> old_video_sinks;
        std::shared_ptr<detail::RemoteAudioSinks> old_audio_sinks;
        std::shared_ptr<detail::LocalVideoSink> old_local_preview_sink;
        {
            std::scoped_lock lock(mutex);
            old_source = std::move(video_source);
            proxied_video_source = nullptr;
            video_track = nullptr;
            audio_track = nullptr;
            audio_source = nullptr;
            old_video_sinks = std::move(remote_video_sinks);
            old_audio_sinks = std::move(remote_audio_sinks);
            old_local_preview_sink = std::move(local_preview_sink);
        }
        // A shared capture goes on for the call's other sessions.
        if (old_source && !shared_source) {
            old_source->stop_capture();
        }
        if (old_video_sinks) {
            old_video_sinks->clear();
        }
        if (old_audio_sinks) {
            old_audio_sinks->clear();
        }
        if (old_local_preview_sink) {
            old_local_preview_sink->clear();
        }
        if (old_pc) {
            old_pc->Close();
        }
    }

    bool local_preview_wanted() const
    {
        if (!connection->is_started()) {
            return false;
        }
        std::scoped_lock lock(mutex);
        return desired_local_preview_enabled;
    }

    webrtc::scoped_refptr<detail::DesktopVideoSource> current_video_source() const
    {
        std::scoped_lock lock(mutex);
        return video_source;
    }

    std::shared_ptr<detail::RemoteAudioSinks> audio_sinks() const
    {
        std::scoped_lock lock(mutex);
        return remote_audio_sinks;
    }

    void on_track(
        webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver)
    {
        std::shared_ptr<detail::RemoteVideoSinks> video_sinks;
        std::shared_ptr<detail::RemoteAudioSinks> sinks;
        {
            std::scoped_lock lock(mutex);
            video_sinks = remote_video_sinks;
            sinks = remote_audio_sinks;
        }
        const auto mid = transceiver->mid();
        const auto track = transceiver->receiver()->track();
        if (!mid || !video_sinks || !sinks) {
            return;
        }
        bool is_video = false;
        if (auto video_track = detail::as_video_track(track)) {
            video_sinks->attach(*mid, std::move(video_track));
            is_video = true;
        } else if (auto audio_track = detail::as_audio_track(track)) {
            sinks->attach(*mid, std::move(audio_track));
        } else {
            return;
        }
        if (callbacks.on_remote_track) {
            callbacks.on_remote_track(*mid, track->id(), is_video);
        }
    }

    void set_sharing_enabled(bool enabled)
    {
        webrtc::scoped_refptr<webrtc::VideoTrackInterface> track;
        {
            std::scoped_lock lock(mutex);
            desired_sharing_enabled = enabled;
            track = video_track;
        }
        if (track) {
            track->set_enabled(enabled);
        }
    }

    void set_system_audio_enabled(bool enabled)
    {
        if (enabled && (!runtime || !runtime->injected_pcm_source)) {
            report_error("screen system audio requires an injected-audio runtime");
            return;
        }
        webrtc::scoped_refptr<webrtc::AudioTrackInterface> track;
        {
            std::scoped_lock lock(mutex);
            desired_system_audio_enabled = enabled;
            track = audio_track;
        }
        if (track) {
            track->set_enabled(enabled);
        }
    }

    void set_local_preview_enabled(bool enabled)
    {
        std::shared_ptr<detail::LocalVideoSink> sink;
        webrtc::scoped_refptr<webrtc::VideoTrackInterface> track;
        {
            std::scoped_lock lock(mutex);
            desired_local_preview_enabled = enabled;
            sink = local_preview_sink;
            track = video_track;
        }
        if (!sink) {
            return;
        }
        if (enabled && callbacks.on_local_video) {
            (void)sink->attach(std::move(track));
        } else {
            sink->clear();
        }
    }

    bool sharing_enabled() const noexcept
    {
        webrtc::scoped_refptr<webrtc::VideoTrackInterface> track;
        bool desired = false;
        {
            std::scoped_lock lock(mutex);
            track = video_track;
            desired = desired_sharing_enabled;
        }
        return track ? track->enabled() : desired;
    }

    bool submit_bgra_frame(std::span<const uint8_t> bgra,
        int width,
        int height,
        int stride,
        int64_t timestamp_us)
    {
        if (!connection->is_started()) {
            return false;
        }
        webrtc::scoped_refptr<detail::DesktopVideoSource> source;
        bool enabled = false;
        {
            std::scoped_lock lock(mutex);
            source = video_source;
            enabled = desired_sharing_enabled;
        }
        return enabled && source
            && source->submit_bgra(
                bgra, width, height, stride, timestamp_us);
    }

    bool start_desktop_capture(DesktopCaptureKind kind,
        int64_t source_id,
        int max_fps,
        int max_width,
        int max_height,
        WindowCaptureMethod window_method)
    {
        auto source = current_video_source();
        if (!source
            || !source->start_capture(kind, source_id, max_fps, max_width,
                max_height, window_method)) {
            return false;
        }
        set_sharing_enabled(true);
        return true;
    }

    void stop_desktop_capture() noexcept
    {
        if (auto source = current_video_source()) {
            source->stop_capture();
        }
    }

    bool desktop_capture_failed() const
    {
        const auto source = current_video_source();
        return source && source->capture_failed();
    }
};

ScreenSession::ScreenSession(
    WebRtcRuntime& runtime,
    ScreenSessionConfig config,
    ScreenSessionCallbacks callbacks,
    const ScreenCapture* capture)
    : impl_(std::make_shared<Impl>(runtime.impl_, config, std::move(callbacks),
          capture ? webrtc::scoped_refptr<detail::DesktopVideoSource>(capture->shared_source())
                  : webrtc::scoped_refptr<detail::DesktopVideoSource> { }))
{
}

ScreenSession::~ScreenSession()
{
    close();
}

ScreenSession::ScreenSession(
    ScreenSession&&) noexcept = default;
ScreenSession& ScreenSession::operator=(
    ScreenSession&&) noexcept = default;

bool ScreenSession::start()
{
    return impl_ && impl_->start();
}

void ScreenSession::close() noexcept
{
    if (impl_) {
        impl_->close();
    }
}

void ScreenSession::apply_answer(std::string_view sdp)
{
    if (impl_) {
        impl_->connection->apply_answer(sdp);
    }
}

void ScreenSession::add_remote_candidate(
    std::string_view candidate,
    std::string_view mid)
{
    if (impl_) {
        impl_->connection->add_remote_candidate(candidate, mid);
    }
}

void ScreenSession::set_sharing_enabled(bool enabled)
{
    if (impl_) {
        impl_->set_sharing_enabled(enabled);
    }
}

void ScreenSession::set_system_audio_enabled(bool enabled)
{
    if (impl_) {
        impl_->set_system_audio_enabled(enabled);
    }
}

void ScreenSession::set_local_preview_enabled(bool enabled)
{
    if (impl_) {
        impl_->set_local_preview_enabled(enabled);
    }
}

bool ScreenSession::sharing_enabled() const noexcept
{
    return impl_ && impl_->sharing_enabled();
}

size_t ScreenSession::remote_stream_slots() const noexcept
{
    return impl_ ? impl_->config.remote_stream_slots : 0;
}

bool ScreenSession::set_remote_audio_enabled(
    std::string_view mid, bool enabled)
{
    auto sinks = impl_ ? impl_->audio_sinks() : nullptr;
    return sinks && sinks->set_enabled(mid, enabled);
}

bool ScreenSession::set_remote_audio_volume(
    std::string_view mid, double volume)
{
    auto sinks = impl_ ? impl_->audio_sinks() : nullptr;
    return sinks && sinks->set_volume(mid, volume);
}

bool ScreenSession::get_stats(
    std::function<void(SessionStats)> callback)
{
    return impl_ && callback
        && impl_->connection->get_stats(
            [callback = std::move(callback)](
                const webrtc::RTCStatsReport& report) {
                callback(detail::parse_session_stats(report));
            });
}

bool ScreenSession::submit_bgra_frame(
    std::span<const uint8_t> bgra,
    int width,
    int height,
    int stride,
    int64_t timestamp_us)
{
    return impl_ && impl_->submit_bgra_frame(bgra, width, height, stride, timestamp_us);
}

bool ScreenSession::desktop_portal_available()
{
    return detail::DesktopVideoSource::portal_available();
}

std::vector<DesktopCaptureSource>
ScreenSession::list_desktop_sources(DesktopCaptureKind kind)
{
    return detail::DesktopVideoSource::sources(kind);
}

DesktopCaptureThumbnail ScreenSession::grab_desktop_thumbnail(
    DesktopCaptureKind kind,
    int64_t source_id,
    int max_width,
    int max_height)
{
    return detail::DesktopVideoSource::grab_thumbnail(
        kind, source_id, max_width, max_height);
}

bool ScreenSession::start_desktop_capture(
    DesktopCaptureKind kind,
    int64_t source_id,
    int max_fps,
    int max_width,
    int max_height,
    WindowCaptureMethod window_method)
{
    return impl_
        && impl_->start_desktop_capture(kind, source_id, max_fps, max_width,
            max_height, window_method);
}

void ScreenSession::stop_desktop_capture() noexcept
{
    if (impl_) {
        impl_->stop_desktop_capture();
    }
}

bool ScreenSession::desktop_capture_failed() const noexcept
{
    return impl_ && impl_->desktop_capture_failed();
}

}

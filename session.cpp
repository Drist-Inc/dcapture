#include "media/video/screen/session.hpp"

#include "media/audio/playback/sinks.hpp"
#include "media/peer_connection.hpp"
#include "media/runtime.hpp"
#include "media/runtime_internal.hpp"
#include "media/video/screen/capture.hpp"
#include "media/video/screen/video_source.hpp"
#include "media/video/sinks.hpp"

#include "api/media_stream_interface.h"
#include "api/peer_connection_interface.h"
#include "api/rtp_transceiver_interface.h"
#include "api/video_track_source_proxy_factory.h"

#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace driscord::media {

    struct ScreenSession::Impl final : std::enable_shared_from_this<Impl> {
        std::shared_ptr<WebRtcRuntime::Impl> runtime;
        const ScreenSessionConfig config;
        const ScreenSessionCallbacks callbacks;
        const webrtc::scoped_refptr<detail::DesktopVideoSource> source;
        const std::shared_ptr<detail::PeerConnectionCore> connection;

        mutable std::mutex mutex;
        webrtc::scoped_refptr<webrtc::VideoTrackInterface> video_track;
        webrtc::scoped_refptr<webrtc::AudioTrackInterface> audio_track;
        std::shared_ptr<detail::RemoteVideoSinks> remote_video_sinks;
        std::shared_ptr<detail::RemoteAudioSinks> remote_audio_sinks;
        bool desired_sharing_enabled;
        bool desired_system_audio_enabled;

        Impl(std::shared_ptr<WebRtcRuntime::Impl> runtime_value,
             ScreenSessionConfig config_value,
             ScreenSessionCallbacks callbacks_value,
             webrtc::scoped_refptr<detail::DesktopVideoSource> source_value)
            : runtime(std::move(runtime_value))
            , config(config_value)
            , callbacks(std::move(callbacks_value))
            , source(std::move(source_value))
            , connection(detail::PeerConnectionCore::make(
                  "screen",
                  callbacks,
                  [this](webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) {
                      on_track(std::move(transceiver));
                  }))
            , desired_sharing_enabled(config.sharing_enabled)
            , desired_system_audio_enabled(config.system_audio_enabled) {}

        ~Impl() { close(); }

        void report_error(std::string message) const { connection->report_error(std::move(message)); }

        int start_bitrate_bps() const {
            return std::min(stream_defaults::kScreenStartBitrateBps, config.max_video_bitrate_bps);
        }

        void reset_bandwidth_estimate() const {
            const auto pc = connection->current_pc();
            if (!pc) {
                return;
            }
            webrtc::BitrateSettings bitrate;
            bitrate.start_bitrate_bps = start_bitrate_bps();
            if (const auto error = pc->SetBitrate(bitrate); !error.ok()) {
                LOG_WARNING() << detail::rtc_error_message("screen bandwidth estimate reset failed", error);
                return;
            }
            LOG_INFO() << "Screen share started: send bandwidth estimate reset to " << *bitrate.start_bitrate_bps / 1000
                       << " kbps";
        }

        bool start() {
            if (config.remote_stream_slots > stream_defaults::kMaxScreenReceiveSlots) {
                report_error("screen receive slot count exceeds the safety limit");
                return false;
            }
            if (config.max_video_bitrate_bps <= 0 ||
                config.max_video_bitrate_bps > stream_defaults::kMaxVideoBitrateBps) {
                report_error("screen video bitrate is outside the safety range");
                return false;
            }
            bool sharing_enabled = false;
            bool system_audio_enabled = false;
            {
                std::scoped_lock lock(mutex);
                sharing_enabled = desired_sharing_enabled;
                system_audio_enabled = desired_system_audio_enabled;
            }
            if (system_audio_enabled && !runtime->injected_pcm_source) {
                report_error("screen system audio requires an injected-audio runtime");
                return false;
            }
            auto new_pc = connection->open(*runtime->factory,
                                           runtime->signaling_thread.get(),
                                           config.ice_servers,
                                           start_bitrate_bps());
            if (!new_pc) {
                return connection->is_started();
            }

            const std::weak_ptr<Impl> weak = weak_from_this();
            auto new_video_sinks =
                std::make_shared<detail::RemoteVideoSinks>([weak](std::string_view mid, DecodedVideoFrameView frame) {
                    if (auto self = weak.lock();
                        self && self->connection->is_started() && self->callbacks.on_remote_video) {
                        self->callbacks.on_remote_video(mid, frame);
                    }
                });
            auto new_audio_sinks = std::make_shared<detail::RemoteAudioSinks>(
                [weak](std::string_view mid, DecodedAudioFrameView frame) {
                    if (auto self = weak.lock();
                        self && self->connection->is_started() && self->callbacks.on_remote_audio) {
                        self->callbacks.on_remote_audio(mid, frame);
                    }
                },
                runtime->signaling_thread.get());
            auto new_video_track =
                runtime->factory->CreateVideoTrack(webrtc::CreateVideoTrackSourceProxy(runtime->signaling_thread.get(),
                                                                                       runtime->worker_thread.get(),
                                                                                       source.get()),
                                                   "driscord-screen-video");
            if (!new_video_track) {
                return connection->abandon(new_pc, "screen video track creation failed");
            }
            new_video_track->set_content_hint(webrtc::VideoTrackInterface::ContentHint::kDetailed);
            new_video_track->set_enabled(sharing_enabled);

            webrtc::AudioOptions audio_options;
            audio_options.echo_cancellation = false;
            audio_options.auto_gain_control = false;
            audio_options.noise_suppression = false;
            audio_options.highpass_filter = false;
            auto new_audio_source = runtime->factory->CreateAudioSource(audio_options);
            auto new_audio_track =
                new_audio_source ? runtime->factory->CreateAudioTrack("driscord-system-audio", new_audio_source.get())
                                 : nullptr;
            if (!new_audio_track) {
                return connection->abandon(new_pc, "screen system-audio track creation failed");
            }
            new_audio_track->set_enabled(system_audio_enabled);

            auto video_sender =
                detail::add_send_transceiver(*new_pc, new_video_track, "driscord-screen", config.max_video_bitrate_bps);
            if (!video_sender.ok()) {
                return connection->abandon(
                    new_pc,
                    detail::rtc_error_message("screen video transceiver creation failed", video_sender.error()));
            }
            static constexpr std::array<std::string_view, 3> kScreenCodecs{"AV1", "VP9", "VP8"};
            detail::prefer_codecs(*runtime->factory, *video_sender.value(), kScreenCodecs, "screen");
            auto video_parameters = video_sender.value()->sender()->GetParameters();
            video_parameters.degradation_preference = webrtc::DegradationPreference::BALANCED;
            if (const auto error = video_sender.value()->sender()->SetParameters(video_parameters); !error.ok()) {
                LOG_WARNING() << detail::rtc_error_message("screen degradation preference failed", error);
            }
            auto audio_sender = detail::add_send_transceiver(*new_pc,
                                                             new_audio_track,
                                                             "driscord-screen",
                                                             stream_defaults::kSystemAudioBitrateBps);
            if (!audio_sender.ok()) {
                return connection->abandon(
                    new_pc,
                    detail::rtc_error_message("screen audio transceiver creation failed", audio_sender.error()));
            }
            if (!detail::add_receive_slots(*new_pc,
                                           config.remote_stream_slots,
                                           {webrtc::MediaType::VIDEO, webrtc::MediaType::AUDIO})) {
                return connection->abandon(new_pc, "screen receive-pair transceiver creation failed");
            }

            const bool adopted = connection->adopt(new_pc, [&] {
                std::scoped_lock lock(mutex);
                video_track = std::move(new_video_track);
                audio_track = std::move(new_audio_track);
                remote_video_sinks = std::move(new_video_sinks);
                remote_audio_sinks = std::move(new_audio_sinks);
            });
            if (!adopted) {
                new_pc->Close();
                return false;
            }
            connection->negotiate(new_pc);
            return true;
        }

        void close() noexcept {
            connection->close([this] {
                std::shared_ptr<detail::RemoteVideoSinks> old_video_sinks;
                std::shared_ptr<detail::RemoteAudioSinks> old_audio_sinks;
                {
                    std::scoped_lock lock(mutex);
                    video_track = nullptr;
                    audio_track = nullptr;
                    old_video_sinks = std::move(remote_video_sinks);
                    old_audio_sinks = std::move(remote_audio_sinks);
                }
                if (old_video_sinks) {
                    old_video_sinks->clear();
                }
                if (old_audio_sinks) {
                    old_audio_sinks->clear();
                }
            });
        }

        std::shared_ptr<detail::RemoteAudioSinks> audio_sinks() const {
            std::scoped_lock lock(mutex);
            return remote_audio_sinks;
        }

        void on_track(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) {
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
                callbacks.on_remote_track(*mid, is_video);
            }
        }

        void set_sharing_enabled(bool enabled) {
            webrtc::scoped_refptr<webrtc::VideoTrackInterface> track;
            bool share_started = false;
            {
                std::scoped_lock lock(mutex);
                share_started = !std::exchange(desired_sharing_enabled, enabled) && enabled;
                track = video_track;
            }
            if (!track) {
                return;
            }
            if (share_started) {
                reset_bandwidth_estimate();
            }
            track->set_enabled(enabled);
        }

        void set_system_audio_enabled(bool enabled) {
            if (enabled && !runtime->injected_pcm_source) {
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
    };

    ScreenSession::ScreenSession(WebRtcRuntime& runtime,
                                 ScreenSessionConfig config,
                                 ScreenSessionCallbacks callbacks,
                                 const ScreenCapture& capture)
        : impl_(std::make_shared<Impl>(runtime.impl_,
                                       config,
                                       std::move(callbacks),
                                       webrtc::scoped_refptr<detail::DesktopVideoSource>(capture.shared_source()))) {}

    ScreenSession::~ScreenSession() { close(); }

    bool ScreenSession::start() { return impl_->start(); }

    void ScreenSession::close() noexcept { impl_->close(); }

    void ScreenSession::apply_answer(std::string_view sdp) { impl_->connection->apply_answer(sdp); }

    void ScreenSession::add_remote_candidate(std::string_view candidate, std::string_view mid) {
        impl_->connection->add_remote_candidate(candidate, mid);
    }

    void ScreenSession::set_sharing_enabled(bool enabled) { impl_->set_sharing_enabled(enabled); }

    void ScreenSession::set_system_audio_enabled(bool enabled) { impl_->set_system_audio_enabled(enabled); }

    bool ScreenSession::set_remote_audio_enabled(std::string_view mid, bool enabled) {
        auto sinks = impl_->audio_sinks();
        return sinks && sinks->set_enabled(mid, enabled);
    }

    bool ScreenSession::set_remote_audio_volume(std::string_view mid, double volume) {
        auto sinks = impl_->audio_sinks();
        return sinks && sinks->set_volume(mid, volume);
    }

    bool ScreenSession::get_stats(std::function<void(SessionStats)> callback) {
        return impl_->connection->get_stats(std::move(callback));
    }

    std::string_view window_capture_method_name(WindowCaptureMethod method) {
        switch (method) {
            case WindowCaptureMethod::Wgc:
                return "wgc";
            case WindowCaptureMethod::Gdi:
                return "gdi";
        }
        LOG_ERROR() << "Window capture: unknown method " << static_cast<int>(method);
        return window_capture_method_name(kDefaultWindowCaptureMethod);
    }

    std::optional<WindowCaptureMethod> parse_window_capture_method(std::string_view name) {
        for (const auto method : {WindowCaptureMethod::Wgc, WindowCaptureMethod::Gdi}) {
            if (name == window_capture_method_name(method)) {
                return method;
            }
        }
        return std::nullopt;
    }
} // namespace driscord::media

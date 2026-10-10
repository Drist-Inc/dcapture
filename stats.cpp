#include "media/video/screen/stats.hpp"

#include "utils/log.hpp"
#include "utils/match.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <iomanip>
#include <sstream>
#include <utility>

namespace {
    using namespace driscord;
    using namespace driscord::media;
    using TimePoint = ScreenStatsTracker::TimePoint;

    struct JitterBuffer {
        uint64_t emitted_count = 0;
        double delay_seconds = 0.0;
        double target_delay_seconds = 0.0;
    };

    struct Gained {
        uint64_t packets_received = 0;
        uint64_t bytes_received = 0;
        uint64_t packets_lost = 0;
        uint64_t frames_decoded = 0;
        uint64_t frames_received = 0;
        bool has_video = false;
        bool decoded_interval_available = false;
        bool received_interval_available = false;
        uint64_t timed_frames_decoded = 0;
        double decode_time_seconds = 0.0;
        std::optional<uint64_t> nacks;
        std::optional<uint64_t> plis;
        uint64_t frames_dropped = 0;
        uint64_t key_frames_decoded = 0;
        uint64_t concealed_samples = 0;
        JitterBuffer buffer;

        Gained& operator+=(const Gained& other) {
            packets_received += other.packets_received;
            bytes_received += other.bytes_received;
            packets_lost += other.packets_lost;
            frames_decoded += other.frames_decoded;
            frames_received += other.frames_received;
            if (other.has_video) {
                decoded_interval_available =
                    (!has_video || decoded_interval_available) && other.decoded_interval_available;
                received_interval_available =
                    (!has_video || received_interval_available) && other.received_interval_available;
                has_video = true;
            }
            timed_frames_decoded += other.timed_frames_decoded;
            decode_time_seconds += other.decode_time_seconds;
            if (other.nacks)
                nacks = nacks.value_or(0) + *other.nacks;
            if (other.plis)
                plis = plis.value_or(0) + *other.plis;
            frames_dropped += other.frames_dropped;
            key_frames_decoded += other.key_frames_decoded;
            concealed_samples += other.concealed_samples;
            buffer.emitted_count += other.buffer.emitted_count;
            buffer.delay_seconds += other.buffer.delay_seconds;
            buffer.target_delay_seconds += other.buffer.target_delay_seconds;
            return *this;
        }
    };

    template<typename Row, typename Field>
    auto gain(const Row& current, const Row& previous, Field field) {
        const auto now = std::invoke(field, current);
        const auto before = std::invoke(field, previous);
        return now >= before ? now - before : decltype(now){0};
    }

    Gained interval(const InboundRtpStream& current, const InboundRtpStream& previous) {
        Gained gained;
        gained.packets_received = gain(current, previous, &InboundRtpStream::packets_received);
        gained.bytes_received = gain(current, previous, &InboundRtpStream::bytes_received);
        gained.packets_lost = static_cast<uint64_t>(gain(current, previous, &InboundRtpStream::packets_lost));
        if (current.nack_count_available && previous.nack_count_available && current.nack_count >= previous.nack_count)
            gained.nacks = current.nack_count - previous.nack_count;
        const auto emitted = gain(current, previous, &InboundRtpStream::jitter_buffer_emitted_count);
        if (emitted > 0) {
            gained.buffer = JitterBuffer{
                .emitted_count = emitted,
                .delay_seconds = gain(current, previous, &InboundRtpStream::jitter_buffer_delay_seconds),
                .target_delay_seconds = gain(current, previous, &InboundRtpStream::jitter_buffer_target_delay_seconds),
            };
        }
        utils::Match(
            current.media,
            [&](const InboundVideo& video) {
                gained.has_video = true;
                if (const auto* before = previous.video()) {
                    gained.frames_decoded = gain(video, *before, &InboundVideo::frames_decoded);
                    gained.decoded_interval_available = video.frames_decoded_available &&
                                                        before->frames_decoded_available &&
                                                        video.frames_decoded >= before->frames_decoded &&
                                                        current.bytes_received >= previous.bytes_received;
                    gained.received_interval_available = video.frames_received && before->frames_received &&
                                                         *video.frames_received >= *before->frames_received &&
                                                         current.bytes_received >= previous.bytes_received;
                    if (gained.received_interval_available)
                        gained.frames_received = *video.frames_received - *before->frames_received;
                    if (gained.decoded_interval_available && video.total_decode_time_seconds &&
                        before->total_decode_time_seconds && std::isfinite(*video.total_decode_time_seconds) &&
                        std::isfinite(*before->total_decode_time_seconds) && *before->total_decode_time_seconds >= 0 &&
                        *video.total_decode_time_seconds >= *before->total_decode_time_seconds) {
                        gained.timed_frames_decoded = gained.frames_decoded;
                        gained.decode_time_seconds =
                            *video.total_decode_time_seconds - *before->total_decode_time_seconds;
                    }
                    gained.frames_dropped = gain(video, *before, &InboundVideo::frames_dropped);
                    gained.key_frames_decoded = gain(video, *before, &InboundVideo::key_frames_decoded);
                    if (video.pli_count_available && before->pli_count_available &&
                        video.pli_count >= before->pli_count)
                        gained.plis = video.pli_count - before->pli_count;
                }
            },
            [&](const InboundAudio& audio) {
                if (const auto* before = previous.audio()) {
                    gained.concealed_samples = gain(audio, *before, &InboundAudio::concealed_samples);
                }
            });
        return gained;
    }

    double per_second(uint64_t count, double seconds) { return static_cast<double>(count) / seconds; }

    ScreenStreamStats::Delays delays(const JitterBuffer& buffer) {
        if (buffer.emitted_count == 0) {
            return {};
        }
        const auto emitted = static_cast<double>(buffer.emitted_count);
        return {
            .actual_ms = buffer.delay_seconds * 1000.0 / emitted,
            .target_ms = buffer.target_delay_seconds * 1000.0 / emitted,
        };
    }

    void video_interval(ScreenStreamStats::Video& result, const Gained& gained, double seconds) {
        result.packets_per_second = per_second(gained.packets_received, seconds);
        result.packets_lost_per_second = per_second(gained.packets_lost, seconds);
        if (gained.decoded_interval_available)
            result.frames_decoded_per_second = per_second(gained.frames_decoded, seconds);
        if (gained.received_interval_available)
            result.frames_received_per_second = per_second(gained.frames_received, seconds);
        if (gained.nacks)
            result.nacks_per_second = per_second(*gained.nacks, seconds);
        if (gained.plis)
            result.plis_per_second = per_second(*gained.plis, seconds);
        result.frames_dropped_per_second = per_second(gained.frames_dropped, seconds);
        result.key_frames_per_second = per_second(gained.key_frames_decoded, seconds);
        result.delays = delays(gained.buffer);
        if (gained.timed_frames_decoded)
            result.decode_ms = gained.decode_time_seconds * 1000.0 / gained.timed_frames_decoded;
    }

    bool stale(const std::optional<TimePoint>& sampled_at, TimePoint now) {
        return sampled_at && now - *sampled_at > ScreenStatsTracker::kStaleAfter;
    }

    std::string_view quality_limitation_name(QualityLimitation reason) {
        switch (reason) {
            case QualityLimitation::None:
                return "none";
            case QualityLimitation::Cpu:
                return "cpu";
            case QualityLimitation::Bandwidth:
                return "bandwidth";
            case QualityLimitation::Other:
                return "other";
        }
        LOG_ERROR() << "Screen stats: unknown quality limitation " << static_cast<int>(reason);
        return "unknown";
    }
} // namespace

namespace driscord::media {

    ScreenStreamStats::Video
    screen_receive_video_stats(const InboundRtpStream& current, const InboundRtpStream* previous, double seconds) {
        const auto* video = current.video();
        if (!video)
            return {};
        ScreenStreamStats::Video result;
        result.decoder = video->decoder_implementation;
        result.decoder_hardware = video->power_efficient_decoder;
        result.codec = current.codec;
        result.width = video->frame_width;
        result.height = video->frame_height;
        result.fps = video->frames_per_second;
        if (previous && previous->video() && previous->mid == current.mid && previous->id == current.id &&
            seconds > 0 && std::isfinite(seconds))
            video_interval(result, interval(current, *previous), seconds);
        return result;
    }

    std::string screen_stats_log(const SessionStats& current, const SessionStats& previous, double seconds) {
        std::ostringstream log;
        log << std::fixed << std::setprecision(2) << "Screen stats: interval_s=" << seconds;
        const auto optional_value = [&log](std::optional<double> value, double scale = 1.0) {
            if (value) {
                log << *value * scale;
            } else {
                log << "n/a";
            }
        };
        log << " available_outgoing_bitrate_bps=";
        optional_value(current.candidate_pair.available_outgoing_bitrate_bps);
        log << " rtt_ms=";
        optional_value(current.candidate_pair.current_round_trip_time_seconds, 1000.0);

        for (const auto& stream : current.outbound) {
            const auto* video = stream.video();
            if (!video) {
                continue;
            }
            log << " outbound[mid=" << stream.mid << " fps=" << video->frames_per_second
                << " size=" << video->frame_width << 'x' << video->frame_height
                << " quality_limitation=" << quality_limitation_name(video->quality_limitation_reason)
                << " target_bitrate_bps=";
            optional_value(stream.target_bitrate_bps);
            const auto before = std::ranges::find(previous.outbound, stream.mid, &OutboundRtpStream::mid);
            if (seconds > 0 && before != previous.outbound.end() && before->video()) {
                log << " cpu_delta_s=" << gain(*video, *before->video(), &OutboundVideo::quality_limitation_cpu_seconds)
                    << " bandwidth_delta_s="
                    << gain(*video, *before->video(), &OutboundVideo::quality_limitation_bandwidth_seconds)
                    << " kbps=" << gain(stream, *before, &OutboundRtpStream::bytes_sent) * 8.0 / seconds / 1000.0
                    << " nack_delta=" << gain(stream, *before, &OutboundRtpStream::nack_count)
                    << " pli_delta=" << gain(*video, *before->video(), &OutboundVideo::pli_count);
            } else {
                log << " deltas=n/a";
            }
            log << ']';
        }
        for (const auto& stream : current.inbound) {
            const auto* video = stream.video();
            if (!video) {
                continue;
            }
            log << " inbound[mid=" << stream.mid << " fps=" << video->frames_per_second;
            const auto* before = previous.find_inbound(stream.mid);
            if (seconds > 0 && before && before->video()) {
                const auto gained = interval(stream, *before);
                log << " packets_lost_delta=" << gained.packets_lost
                    << " frames_dropped_delta=" << gained.frames_dropped
                    << " kbps=" << gained.bytes_received * 8.0 / seconds / 1000.0 << " jitter_buffer_ms=";
                optional_value(delays(gained.buffer).actual_ms);
            } else {
                log << " deltas=n/a";
            }
            log << ']';
        }
        return log.str();
    }

    void ScreenStatsTracker::forget(const std::string& peer_id) { cache_by_peer_.erase(peer_id); }

    uint64_t ScreenStatsTracker::generation() const { return session_generation_; }

    void ScreenStatsTracker::reset_session() {
        cache_by_peer_.clear();
        request_in_flight_ = false;
        ++session_generation_;
    }

    ScreenStreamStats ScreenStatsTracker::poll(std::string_view peer_id,
                                               bool session_available,
                                               std::optional<uint64_t>& request,
                                               TimePoint now) {
        const auto cached = cache_by_peer_.find(std::string(peer_id));
        const bool fresh = cached != cache_by_peer_.end() && !stale(cached->second.sampled_at, now);
        request = session_available && !request_in_flight_ ? std::optional(session_generation_) : std::nullopt;
        if (request) {
            request_in_flight_ = true;
        }
        return fresh ? cached->second.stats : ScreenStreamStats{};
    }

    void ScreenStatsTracker::request_failed(uint64_t session_generation) {
        if (session_generation == session_generation_) {
            request_in_flight_ = false;
        }
    }

    void ScreenStatsTracker::consume(const SessionStats& stats,
                                     uint64_t session_generation,
                                     const Bindings& bindings,
                                     const Peers& watched,
                                     TimePoint now) {
        if (session_generation != session_generation_) {
            return;
        }
        for (const auto& peer : watched) {
            update_peer(peer, stats, bindings, now, cache_by_peer_[peer]);
        }
        request_in_flight_ = false;
    }

    void ScreenStatsTracker::consume_published(const SessionStats& stats,
                                               uint64_t session_generation,
                                               const std::string& self,
                                               const Bindings& published,
                                               TimePoint now) {
        if (session_generation != session_generation_ || self.empty())
            return;
        if (published.empty()) {
            cache_by_peer_.erase(self);
            return;
        }
        auto& cache = cache_by_peer_[self];
        if (stale(cache.sampled_at, now))
            cache = Cache{};
        if (cache.sampled_at && now <= *cache.sampled_at)
            return;
        const double seconds = cache.sampled_at ? std::chrono::duration<double>(now - *cache.sampled_at).count() : 0.0;
        ScreenStreamStats measured{.outgoing = true};
        std::vector<OutboundRtpStream> streams;
        uint64_t bytes = 0, encoded = 0;
        double encode_time = 0.0;
        bool have_encoder = false, hardware = true;
        std::set<std::string> codec_names, encoder_names;
        for (const auto& stream : stats.outbound) {
            const auto binding = published.find(stream.mid);
            if (binding == published.end() || binding->second != self)
                continue;
            streams.push_back(stream);
            const auto before = std::ranges::find_if(cache.outbound, [&](const auto& previous) {
                return previous.mid == stream.mid && previous.rid == stream.rid && previous.id == stream.id;
            });
            const bool interval_available = seconds > 0 && before != cache.outbound.end();
            const auto packets = interval_available ? gain(stream, *before, &OutboundRtpStream::packets_sent) : 0;
            if (interval_available)
                bytes += gain(stream, *before, &OutboundRtpStream::bytes_sent);
            const auto* video = stream.video();
            if (!video) {
                if (interval_available)
                    measured.audio.packets_per_second += per_second(packets, seconds);
                continue;
            }
            const auto* previous_video = interval_available ? before->video() : nullptr;
            if (static_cast<uint64_t>(video->source_width) * video->source_height >=
                static_cast<uint64_t>(measured.video.source_width) * measured.video.source_height) {
                measured.video.source_width = video->source_width;
                measured.video.source_height = video->source_height;
                measured.video.source_fps = video->source_frames_per_second;
            }
            const auto frames = previous_video ? gain(*video, *previous_video, &OutboundVideo::frames_encoded) : 0;
            const auto sent = previous_video ? gain(*video, *previous_video, &OutboundVideo::frames_sent) : 0;
            const bool active =
                video->frames_per_second > 0 || frames || sent || (!cache.sampled_at && video->frames_encoded > 0);
            if (!active)
                continue;
            if (!stream.codec.empty())
                codec_names.insert(stream.codec);
            measured.video.transmitting = measured.video.transmitting || video->frames_per_second > 0 || frames || sent;
            if (!video->encoder_implementation.empty()) {
                encoder_names.insert(video->encoder_implementation);
                have_encoder = true;
            }
            hardware = hardware && !video->encoder_implementation.empty() && video->power_efficient_encoder;
            if (stream.target_bitrate_bps)
                measured.video.target_kbps += *stream.target_bitrate_bps / 1000.0;
            if (static_cast<uint64_t>(video->frame_width) * video->frame_height >=
                static_cast<uint64_t>(measured.video.width) * measured.video.height) {
                measured.video.width = video->frame_width;
                measured.video.height = video->frame_height;
                measured.video.fps = video->frames_per_second;
                measured.video.layer = stream.rid;
                measured.video.limitation = video->quality_limitation_reason;
            }
            if (previous_video) {
                encoded += frames;
                encode_time += gain(*video, *previous_video, &OutboundVideo::total_encode_time_seconds);
                measured.video.packets_per_second += per_second(packets, seconds);
                measured.video.key_frames_per_second +=
                    per_second(gain(*video, *previous_video, &OutboundVideo::key_frames_encoded), seconds);
                measured.video.frames_encoded_per_second =
                    std::max(measured.video.frames_encoded_per_second, per_second(frames, seconds));
                measured.video.frames_sent_per_second =
                    std::max(measured.video.frames_sent_per_second, per_second(sent, seconds));
            }
        }
        for (const auto& name : codec_names) {
            if (!measured.video.codec.empty())
                measured.video.codec += "; ";
            measured.video.codec += name;
        }
        for (const auto& name : encoder_names) {
            if (!measured.video.encoder.empty())
                measured.video.encoder += "; ";
            measured.video.encoder += name;
        }
        measured.video.encoder_hardware = have_encoder && hardware;
        measured.video.encode_ms = encoded ? encode_time * 1000.0 / static_cast<double>(encoded) : 0.0;
        measured.measured_kbps =
            seconds > 0 ? static_cast<int>(std::lround(static_cast<double>(bytes) * 8.0 / seconds / 1000.0)) : 0;
        cache.stats = std::move(measured);
        cache.outbound = std::move(streams);
        cache.sampled_at = now;
    }

    void ScreenStatsTracker::update_peer(const std::string& peer_id,
                                         const SessionStats& stats,
                                         const Bindings& bindings,
                                         TimePoint now,
                                         Cache& cache) {
        if (stale(cache.sampled_at, now)) {
            cache = Cache{};
        }
        if (cache.sampled_at && now <= *cache.sampled_at) {
            return;
        }

        std::vector<InboundRtpStream> streams;
        Gained video;
        Gained audio;
        for (const auto& inbound : stats.inbound) {
            const auto binding = bindings.find(inbound.mid);
            if (binding == bindings.end() || binding->second != peer_id) {
                continue;
            }
            streams.push_back(inbound);
            const auto previous = std::ranges::find_if(cache.streams, [&](const auto& before) {
                return before.mid == inbound.mid && before.id == inbound.id;
            });
            if (previous == cache.streams.end()) {
                continue;
            }
            auto& kind = utils::Match(
                inbound.media,
                [&video](const InboundVideo&) -> Gained& { return video; },
                [&audio](const InboundAudio&) -> Gained& { return audio; });
            kind += interval(inbound, *previous);
        }

        if (streams.empty()) {
            cache = Cache{};
            return;
        }

        const InboundRtpStream* picture = nullptr;
        for (const auto& stream : streams) {
            const auto* decoded = stream.video();
            if (!decoded)
                continue;
            const bool active = decoded->frames_per_second > 0;
            const bool selected_active = picture && picture->video()->frames_per_second > 0;
            if (!picture || (active && !selected_active) ||
                (active == selected_active &&
                 static_cast<uint64_t>(decoded->frame_width) * decoded->frame_height >=
                     static_cast<uint64_t>(picture->video()->frame_width) * picture->video()->frame_height)) {
                picture = &stream;
            }
        }
        ScreenStreamStats::Video metadata;
        if (picture)
            metadata = screen_receive_video_stats(*picture, nullptr, 0);
        const auto previous_at = std::exchange(cache.sampled_at, now);
        cache.streams = std::move(streams);
        if (!previous_at) {
            cache.stats = ScreenStreamStats{};
            cache.stats.video = std::move(metadata);
            return;
        }

        const double seconds = std::chrono::duration<double>(now - *previous_at).count();
        ScreenStreamStats measured{
            .measured_kbps = static_cast<int>(
                std::llround(per_second(video.bytes_received + audio.bytes_received, seconds) * 8.0 / 1000.0)),
            .video = std::move(metadata),
            .audio =
                {
                    .packets_per_second = per_second(audio.packets_received, seconds),
                    .packets_lost_per_second = per_second(audio.packets_lost, seconds),
                    .concealed_samples_per_second = per_second(audio.concealed_samples, seconds),
                    .delays = delays(audio.buffer),
                },
            .history = std::move(cache.stats.history),
        };
        video_interval(measured.video, video, seconds);
        measured.history.push_back({.video = measured.video.delays, .audio = measured.audio.delays});
        if (measured.history.size() > ScreenStreamStats::kHistory) {
            measured.history.erase(measured.history.begin(),
                                   measured.history.end() - static_cast<std::ptrdiff_t>(ScreenStreamStats::kHistory));
        }
        cache.stats = std::move(measured);
    }

} // namespace driscord::media

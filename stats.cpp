// What a watched stream's numbers say, per second: each sample is measured
// against the one before it for the same peer, over the time between them,
// so a rate is what the stream did in that interval and a jitter-buffer
// delay what the buffer held then, not an average since it was bound. A
// peer keeps its last sample and the history of its delays until its
// binding changes, it is no longer watched or nobody asked for a while.
#include "media/video/screen/stats.hpp"

#include "utils/match.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>

namespace driscord::media {
namespace {

    using TimePoint = ScreenStatsTracker::TimePoint;

    // W3C jitterBuffer{,Target}Delay are sums over what the buffer emitted.
    struct JitterBuffer {
        uint64_t emitted_count = 0;
        double delay_seconds = 0.0;
        double target_delay_seconds = 0.0;
    };

    // What one kind of a peer's streams gained since the previous sample.
    struct Gained {
        uint64_t packets_received = 0;
        uint64_t bytes_received = 0;
        uint64_t packets_lost = 0;
        uint64_t frames_decoded = 0;
        uint64_t frames_dropped = 0;
        uint64_t key_frames_decoded = 0;
        uint64_t concealed_samples = 0;
        JitterBuffer buffer;

        Gained& operator+=(const Gained& other)
        {
            packets_received += other.packets_received;
            bytes_received += other.bytes_received;
            packets_lost += other.packets_lost;
            frames_decoded += other.frames_decoded;
            frames_dropped += other.frames_dropped;
            key_frames_decoded += other.key_frames_decoded;
            concealed_samples += other.concealed_samples;
            buffer.emitted_count += other.buffer.emitted_count;
            buffer.delay_seconds += other.buffer.delay_seconds;
            buffer.target_delay_seconds += other.buffer.target_delay_seconds;
            return *this;
        }
    };

    // A counter that went back (a stream that started over) gained nothing.
    template <typename Row, typename Field>
    auto gain(const Row& current, const Row& previous, Field field)
    {
        const auto now = std::invoke(field, current);
        const auto before = std::invoke(field, previous);
        return now >= before ? now - before : decltype(now) { 0 };
    }

    // A buffer that emitted nothing in the interval measured no delay.
    Gained interval(const InboundRtpStream& current, const InboundRtpStream& previous)
    {
        Gained gained;
        gained.packets_received = gain(current, previous, &InboundRtpStream::packets_received);
        gained.bytes_received = gain(current, previous, &InboundRtpStream::bytes_received);
        gained.packets_lost = static_cast<uint64_t>(gain(current, previous, &InboundRtpStream::packets_lost));
        const auto emitted = gain(current, previous, &InboundRtpStream::jitter_buffer_emitted_count);
        if (emitted > 0) {
            gained.buffer = JitterBuffer {
                .emitted_count = emitted,
                .delay_seconds = gain(current, previous, &InboundRtpStream::jitter_buffer_delay_seconds),
                .target_delay_seconds
                = gain(current, previous, &InboundRtpStream::jitter_buffer_target_delay_seconds),
            };
        }
        utils::Match(
            current.media,
            [&](const InboundVideo& video) {
                if (const auto* before = previous.video()) {
                    gained.frames_decoded = gain(video, *before, &InboundVideo::frames_decoded);
                    gained.frames_dropped = gain(video, *before, &InboundVideo::frames_dropped);
                    gained.key_frames_decoded = gain(video, *before, &InboundVideo::key_frames_decoded);
                }
            },
            [&](const InboundAudio& audio) {
                if (const auto* before = previous.audio()) {
                    gained.concealed_samples = gain(audio, *before, &InboundAudio::concealed_samples);
                }
            });
        return gained;
    }

    double per_second(uint64_t count, double seconds)
    {
        return static_cast<double>(count) / seconds;
    }

    ScreenStreamStats::Delays delays(const JitterBuffer& buffer)
    {
        if (buffer.emitted_count == 0) {
            return { };
        }
        const auto emitted = static_cast<double>(buffer.emitted_count);
        return {
            .actual_ms = buffer.delay_seconds * 1000.0 / emitted,
            .target_ms = buffer.target_delay_seconds * 1000.0 / emitted,
        };
    }

    // Numbers nobody asked for in kStaleAfter belong to a pause: the next
    // sample starts over rather than average over it.
    bool stale(const std::optional<TimePoint>& sampled_at, TimePoint now)
    {
        return sampled_at && now - *sampled_at > ScreenStatsTracker::kStaleAfter;
    }

}

void ScreenStatsTracker::set_binding(
    std::string mid, std::optional<std::string> peer_id)
{
    const auto old = bindings_.find(mid);
    const bool changed = old == bindings_.end()
        ? peer_id.has_value()
        : !peer_id || old->second != *peer_id;
    if (!changed) {
        return;
    }

    if (old != bindings_.end()) {
        cache_by_peer_.erase(old->second);
    }
    if (peer_id) {
        cache_by_peer_.erase(*peer_id);
        bindings_[std::move(mid)] = std::move(*peer_id);
    } else {
        bindings_.erase(old);
    }
}

void ScreenStatsTracker::set_watched(std::string peer_id, bool watched)
{
    if (watched) {
        watched_peers_.insert(std::move(peer_id));
    } else {
        watched_peers_.erase(peer_id);
        cache_by_peer_.erase(peer_id);
    }
}

void ScreenStatsTracker::clear_watched()
{
    watched_peers_.clear();
    cache_by_peer_.clear();
}

void ScreenStatsTracker::remove_peer(std::string_view peer_id)
{
    const std::string peer(peer_id);
    watched_peers_.erase(peer);
    cache_by_peer_.erase(peer);
    std::erase_if(bindings_, [&peer](const auto& binding) { return binding.second == peer; });
}

void ScreenStatsTracker::reset_session()
{
    bindings_.clear();
    cache_by_peer_.clear();
    request_in_flight_ = false;
    ++session_generation_;
}

ScreenStatsTracker::Poll ScreenStatsTracker::poll(
    std::string_view peer_id, bool session_available, TimePoint now)
{
    const auto cached = cache_by_peer_.find(std::string(peer_id));
    const bool fresh = cached != cache_by_peer_.end() && !stale(cached->second.sampled_at, now);
    Poll result {
        .stats = fresh ? cached->second.stats : ScreenStreamStats { },
        .start_request = session_available && !request_in_flight_,
        .session_generation = session_generation_,
    };
    if (result.start_request) {
        request_in_flight_ = true;
    }
    return result;
}

void ScreenStatsTracker::request_failed(uint64_t session_generation)
{
    if (session_generation == session_generation_) {
        request_in_flight_ = false;
    }
}

void ScreenStatsTracker::consume(SessionStats stats,
    uint64_t session_generation,
    TimePoint now)
{
    if (session_generation != session_generation_) {
        return;
    }
    for (const auto& peer : watched_peers_) {
        update_peer(peer, stats, now, cache_by_peer_[peer]);
    }
    request_in_flight_ = false;
}

// The first sample of a peer, after its binding changed or a pause, only
// starts the interval the next one measures; a peer none of whose streams
// the stats carry has nothing to measure.
void ScreenStatsTracker::update_peer(std::string_view peer_id,
    const SessionStats& stats,
    TimePoint now,
    Cache& cache) const
{
    if (stale(cache.sampled_at, now)) {
        cache = Cache { };
    }
    if (cache.sampled_at && now <= *cache.sampled_at) {
        return;
    }

    std::vector<InboundRtpStream> streams;
    Gained video;
    Gained audio;
    for (const auto& inbound : stats.inbound) {
        const auto binding = bindings_.find(inbound.mid);
        if (binding == bindings_.end() || binding->second != peer_id) {
            continue;
        }
        streams.push_back(inbound);
        const auto previous = std::ranges::find(cache.streams, inbound.mid, &InboundRtpStream::mid);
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
        cache = Cache { };
        return;
    }

    const auto previous_at = std::exchange(cache.sampled_at, now);
    cache.streams = std::move(streams);
    if (!previous_at) {
        cache.stats = ScreenStreamStats { };
        return;
    }

    const double seconds = std::chrono::duration<double>(now - *previous_at).count();
    ScreenStreamStats measured {
        .measured_kbps = static_cast<int>(std::llround(
            per_second(video.bytes_received + audio.bytes_received, seconds) * 8.0 / 1000.0)),
        .video = {
            .packets_per_second = per_second(video.packets_received, seconds),
            .packets_lost_per_second = per_second(video.packets_lost, seconds),
            .frames_decoded_per_second = per_second(video.frames_decoded, seconds),
            .frames_dropped_per_second = per_second(video.frames_dropped, seconds),
            .key_frames_per_second = per_second(video.key_frames_decoded, seconds),
            .delays = delays(video.buffer),
        },
        .audio = {
            .packets_per_second = per_second(audio.packets_received, seconds),
            .packets_lost_per_second = per_second(audio.packets_lost, seconds),
            .concealed_samples_per_second = per_second(audio.concealed_samples, seconds),
            .delays = delays(audio.buffer),
        },
        .history = std::move(cache.stats.history),
    };
    measured.history.push_back({ .video = measured.video.delays, .audio = measured.audio.delays });
    if (measured.history.size() > ScreenStreamStats::kHistory) {
        measured.history.erase(measured.history.begin(),
            measured.history.end() - static_cast<std::ptrdiff_t>(ScreenStreamStats::kHistory));
    }
    cache.stats = std::move(measured);
}

}

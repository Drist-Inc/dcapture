#pragma once

#include "media/livekit_client.hpp"
#include "media/media_config.hpp"
#include "media/stats.hpp"
#include "utils/metrics.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace driscord::media {

    [[nodiscard]] ScreenStreamStats::Video
    screen_receive_video_stats(const InboundRtpStream& current, const InboundRtpStream* previous, double seconds);

    class ScreenStatsTracker final {
    public:
        using TimePoint = utils::MetricsClock::time_point;

        static constexpr auto kStaleAfter = kScreenStatsStale;

        using Bindings = std::unordered_map<std::string, std::string>;
        using Peers = std::unordered_set<std::string>;

        void reset_session();

        [[nodiscard]] ScreenStreamStats poll(std::string_view peer_id,
                                             TimePoint now = utils::MetricsClock::now()) const;
        void consume(const SessionStats& stats,
                     const Bindings& bindings,
                     const Peers& watched,
                     TimePoint now = utils::MetricsClock::now());
        void consume_published(const SessionStats& stats,
                               const std::string& self,
                               const Bindings& published,
                               TimePoint now = utils::MetricsClock::now());

    private:
        struct Cache {
            ScreenStreamStats stats;
            std::vector<InboundRtpStream> streams;
            std::vector<OutboundRtpStream> outbound;
            std::optional<TimePoint> sampled_at;
        };

        static void update_peer(const std::string& peer_id,
                                const SessionStats& stats,
                                const Bindings& bindings,
                                TimePoint now,
                                Cache& cache);

        std::unordered_map<std::string, Cache> cache_by_peer_;
    };

    class CallStatsTracker final {
    public:
        struct Snapshot {
            VoiceCallStats voice;
            std::map<std::string, ScreenStreamStats> screens;
        };

        explicit CallStatsTracker(std::function<std::string(const std::string&)> peer_key);
        void reset_session();
        Snapshot consume(LiveKitPort::Stats stats,
                         const std::string& self,
                         ScreenStatsTracker::TimePoint now = utils::MetricsClock::now());

    private:
        const std::function<std::string(const std::string&)> peer_key_;
        ScreenStatsTracker screens_;
    };

} // namespace driscord::media

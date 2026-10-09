#pragma once

#include "media/media_config.hpp"
#include "media/stats.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace driscord::media {

    [[nodiscard]] std::string
    screen_stats_log(const SessionStats& current, const SessionStats& previous, double seconds);

    [[nodiscard]] ScreenStreamStats::Video
    screen_receive_video_stats(const InboundRtpStream& current, const InboundRtpStream* previous, double seconds);

    class ScreenStatsTracker final {
    public:
        using TimePoint = std::chrono::steady_clock::time_point;

        static constexpr auto kStaleAfter = kScreenStatsStale;

        using Bindings = std::unordered_map<std::string, std::string>;
        using Peers = std::unordered_set<std::string>;

        void forget(const std::string& peer_id);
        void reset_session();
        [[nodiscard]] uint64_t generation() const;

        [[nodiscard]] ScreenStreamStats poll(std::string_view peer_id,
                                             bool session_available,
                                             std::optional<uint64_t>& request,
                                             TimePoint now = std::chrono::steady_clock::now());
        void request_failed(uint64_t session_generation);
        void consume(const SessionStats& stats,
                     uint64_t session_generation,
                     const Bindings& bindings,
                     const Peers& watched,
                     TimePoint now = std::chrono::steady_clock::now());
        void consume_published(const SessionStats& stats,
                               uint64_t session_generation,
                               const std::string& self,
                               const Bindings& published,
                               TimePoint now = std::chrono::steady_clock::now());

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
        bool request_in_flight_ = false;
        uint64_t session_generation_ = 0;
    };

} // namespace driscord::media

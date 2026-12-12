#include "media/video/screen/playout.hpp"

#include "media/media_config.hpp"
#include "media/stats.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace driscord::media::detail {
    namespace {
        using namespace std::chrono_literals;
        using Milliseconds = std::chrono::milliseconds;

        double milliseconds(double seconds) { return std::isfinite(seconds) && seconds > 0 ? seconds * 1000.0 : 0.0; }

        Milliseconds target(double ms, Milliseconds low, Milliseconds high) {
            return Milliseconds(std::lround(std::clamp(ms, double(low.count()), double(high.count()))));
        }
    } // namespace

    void ScreenPlayout::observe(uint32_t rtp_timestamp, Clock::time_point now) {
        std::scoped_lock lock(mutex_);
        const auto previous = std::exchange(last_frame_, now);
        // Unsigned subtraction also covers the normal wrap of the 90 kHz clock.
        const uint32_t ticks = rtp_timestamp - std::exchange(last_timestamp_, rtp_timestamp);
        if (!previous || !ticks || now <= *previous || now - *previous > kScreenStatsStale)
            return;

        const auto source = std::chrono::duration<double>(double(ticks) / kVideoRtpClockHz);
        // Static screen heartbeats, discontinuities and reordered timestamps do not
        // describe the cadence of moving video.
        if (source >= kCaptureIdleRepeatEvery)
            return;
        cadence_.ticks += ticks;
        ++cadence_.intervals;
        if (now - *previous > source + std::max(source / 2, std::chrono::duration<double>(kScreenCadenceTolerance)))
            ++cadence_.late;
    }

    std::chrono::milliseconds ScreenPlayout::delay() const { return delay_; }

    std::chrono::milliseconds
    ScreenPlayout::update(const InboundRtpStream* stream, std::optional<double> rtt_seconds, Clock::time_point now) {
        const auto* video = stream ? stream->video() : nullptr;
        // A missed report or a brief delivery gap is not evidence that the path recovered.
        // Keep the last moving baseline so repeated empty polls cannot extend its lifetime.
        if (previous_ && now - previous_->at <= kScreenStatsStale &&
            (!stream || (video && previous_->id == stream->id &&
                         (!stream->packets_received_available || stream->packets_received == previous_->received))))
            return delay_;
        if (!video || !stream->packets_received_available) {
            previous_.reset();
            std::scoped_lock lock(mutex_);
            last_frame_.reset();
            cadence_ = {};
            return delay_ = 0ms;
        }
        if (previous_ && previous_->id == stream->id && now - previous_->at < kScreenPlayoutSampleMin)
            return delay_;

        Cadence cadence;
        {
            std::scoped_lock lock(mutex_);
            cadence = std::exchange(cadence_, {});
        }
        const auto before = std::exchange(
            previous_,
            Baseline{
                .at = now,
                .id = stream->id,
                .received = stream->packets_received,
                .lost = stream->packets_lost_available ? std::optional(stream->packets_lost) : std::nullopt,
                .nacks = stream->nack_count_available ? std::optional(stream->nack_count) : std::nullopt,
            });
        if (!before || before->id != stream->id || now - before->at > kScreenStatsStale ||
            stream->packets_received <= before->received) {
            hold_until_ = {};
            return delay_ = 0ms;
        }

        const double seconds = std::chrono::duration<double>(now - before->at).count();
        const double received = double(stream->packets_received - before->received);
        // Late packets may reduce cumulative RTP loss. Never turn that correction into a burst.
        const double lost =
            before->lost && previous_->lost ? std::max(0.0, double(*previous_->lost) - double(*before->lost)) : 0.0;
        const double loss = lost / (received + lost);
        const double nacks = before->nacks && previous_->nacks && *previous_->nacks >= *before->nacks
                                 ? (*previous_->nacks - *before->nacks) / seconds
                                 : 0.0;
        const double jitter = milliseconds(stream->jitter_seconds);
        const double fps =
            cadence.intervals ? double(kVideoRtpClockHz) * cadence.intervals / cadence.ticks : video->frames_per_second;
        const double frame =
            1000.0 / (std::isfinite(fps) && fps > 0 ? std::min(fps, double(kMaxScreenFps)) : kDefaultScreenFps);
        const double rtt = milliseconds(rtt_seconds.value_or(0.0));
        const bool uneven = cadence.late >= 2 && cadence.late >= kScreenLateFrameFraction * cadence.intervals;
        const bool impaired = loss >= kScreenModerateLossFraction || nacks >= kScreenModerateNacksPerSecond ||
                              jitter >= kScreenModerateJitter.count();
        const bool unstable = loss >= kScreenUnstableLossFraction || nacks >= kScreenUnstableNacksPerSecond ||
                              jitter >= kScreenUnstableJitter.count() || (impaired && uneven);

        // Leave one source frame after repair. With only sporadic loss reserve a
        // half RTT. The native RTP scheduler remains the sole owner of frames.
        auto desired = target(frame, kScreenPlayoutStableMin, kScreenPlayoutStableMax);
        if (unstable)
            desired = target(rtt + frame, kScreenPlayoutUnstableMin, kScreenPlayoutUnstableMax);
        else if (impaired)
            desired = target(rtt / 2 + frame, kScreenPlayoutModerateMin, kScreenPlayoutModerateMax);

        if (desired > delay_ + kScreenPlayoutDeadband || (unstable && delay_ < kScreenPlayoutUnstableMin)) {
            delay_ = desired;
            hold_until_ = now + kScreenPlayoutHold;
        } else if (desired + kScreenPlayoutDeadband >= delay_) {
            hold_until_ = now + kScreenPlayoutHold;
        } else if (now >= hold_until_) {
            // Finish recovery at the target, even when the last step lands inside the deadband.
            const auto next = delay_ - kScreenPlayoutRecoveryStep;
            delay_ = next <= desired + kScreenPlayoutDeadband ? desired : next;
            hold_until_ = now + client_config::kStatsInterval;
        }
        return delay_;
    }
} // namespace driscord::media::detail

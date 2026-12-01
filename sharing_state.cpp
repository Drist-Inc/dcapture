#include "media/video/screen/sharing_state.hpp"

#include "media/media_config.hpp"
#include "media/types.hpp"
#include "utils/log.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace driscord::media {

    std::vector<stream_defaults::ScreenResolution> fitting_screen_resolutions(int width, int height) {
        std::vector<stream_defaults::ScreenResolution> fitting;
        std::ranges::copy_if(
            stream_defaults::kScreenResolutions,
            std::back_inserter(fitting),
            [width, height](const auto& preset) { return preset.width <= width && preset.height <= height; });
        if (fitting.empty()) {
            fitting.push_back(stream_defaults::kScreenResolutions.back());
        }
        return fitting;
    }

    std::span<const int> screen_frame_rates(int width, int height) {
        const auto& presets = stream_defaults::kScreenResolutions;
        const auto preset = std::ranges::find_if(presets, [width, height](const auto& resolution) {
            return resolution.width == width && resolution.height == height;
        });
        const auto& rates = stream_defaults::kScreenFrameRates;
        if (preset == presets.end())
            return rates;
        const auto first = std::ranges::find_if(rates, [preset](int fps) { return fps <= preset->max_fps; });
        return {first, rates.end()};
    }

    int normalized_screen_fps(int width, int height, int fps) {
        const auto rates = screen_frame_rates(width, height);
        const auto selected = std::ranges::find_if(rates, [fps](int allowed) { return allowed <= fps; });
        return selected == rates.end() ? rates.back() : *selected;
    }

    int max_screen_bitrate_bps(int width, int height, int max_fps, VideoCodec codec) {
        if (width <= 0 || height <= 0 || max_fps <= 0)
            return 0;
        constexpr auto full = stream_defaults::kScreenResolutions.front();
        const double share = std::min(1.0, double(width) * height / (double(full.width) * full.height));
        const double fps_share = double(std::min(max_fps, kMaxScreenFps)) / stream_defaults::kScreenBitrateReferenceFps;
        const double codec_multiplier = codec == VideoCodec::H264 ? stream_defaults::kScreenH264BitrateMultiplier : 1.0;
        const double budget = stream_defaults::kMaxScreenBitrateBps *
                              std::pow(share, stream_defaults::kVideoBitrateExponent) *
                              std::pow(fps_share, stream_defaults::kScreenBitrateFpsExponent) * codec_multiplier;
        return static_cast<int>(std::min(double(stream_defaults::kMaxScreenBitrateBps), budget));
    }

    void SharingState::start(bool audio, bool capture_paused) {
        phase_ = audio ? (capture_paused ? Phase::PausedScreenWithAudio : Phase::ScreenWithAudio)
                       : (capture_paused ? Phase::PausedScreen : Phase::Screen);
    }

    bool SharingState::stop() { return std::exchange(phase_, Phase::Off) != Phase::Off; }

    bool SharingState::follow_capture(bool paused) {
        if (!active() || paused == this->paused()) {
            return false;
        }
        start(outgoing() == Outgoing::ScreenWithAudio, paused);
        return true;
    }

    bool SharingState::active() const { return phase_ != Phase::Off; }

    bool SharingState::paused() const { return state() == State::Paused; }

    SharingState::Outgoing SharingState::outgoing() const {
        switch (phase_) {
            case Phase::Off:
                return Outgoing::Off;
            case Phase::Screen:
            case Phase::PausedScreen:
                return Outgoing::Screen;
            case Phase::ScreenWithAudio:
            case Phase::PausedScreenWithAudio:
                return Outgoing::ScreenWithAudio;
        }
        LOG_ERROR() << "Screen share: unknown phase " << static_cast<int>(phase_);
        return Outgoing::Off;
    }

    SharingState::State SharingState::state() const {
        switch (phase_) {
            case Phase::Off:
                return State::Off;
            case Phase::Screen:
            case Phase::ScreenWithAudio:
                return State::Live;
            case Phase::PausedScreen:
            case Phase::PausedScreenWithAudio:
                return State::Paused;
        }
        LOG_ERROR() << "Screen share: unknown phase " << static_cast<int>(phase_);
        return State::Off;
    }

} // namespace driscord::media

#include "media/video/screen/sharing_state.hpp"

#include "utils/log.hpp"

#include <algorithm>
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

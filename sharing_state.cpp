#include "media/video/screen/sharing_state.hpp"

#include "utils/log.hpp"

#include <utility>

namespace driscord::media {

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

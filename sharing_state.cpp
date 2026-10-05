#include "media/video/screen/sharing_state.hpp"

namespace driscord::media {

void SharingState::start(bool audio, bool capture_paused)
{
    state_ = capture_paused ? State::Paused : State::Live;
    audio_ = audio;
}

bool SharingState::stop()
{
    const bool was_on = active();
    state_ = State::Off;
    audio_ = false;
    return was_on;
}

bool SharingState::follow_capture(bool paused)
{
    const auto next = paused ? State::Paused : State::Live;
    switch (state_) {
    case State::Off:
        return false;
    case State::Live:
    case State::Paused:
        return std::exchange(state_, next) != next;
    }
    LOG_ERROR() << "Screen share: unknown state " << static_cast<int>(state_);
    return false;
}

bool SharingState::active() const
{
    switch (state_) {
    case State::Off:
        return false;
    case State::Live:
    case State::Paused:
        return true;
    }
    LOG_ERROR() << "Screen share: unknown state " << static_cast<int>(state_);
    return false;
}

bool SharingState::paused() const
{
    switch (state_) {
    case State::Off:
    case State::Live:
        return false;
    case State::Paused:
        return true;
    }
    LOG_ERROR() << "Screen share: unknown state " << static_cast<int>(state_);
    return false;
}

SharingState::Outgoing SharingState::outgoing() const
{
    switch (state_) {
    case State::Off:
        return Outgoing::Off;
    case State::Live:
    case State::Paused:
        return audio_ ? Outgoing::ScreenWithAudio : Outgoing::Screen;
    }
    LOG_ERROR() << "Screen share: unknown state " << static_cast<int>(state_);
    return Outgoing::Off;
}

SharingState::State SharingState::state() const
{
    return state_;
}

}

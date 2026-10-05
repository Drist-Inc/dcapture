#pragma once

#include "utils/log.hpp"

#include <utility>

namespace driscord::media {

class SharingState final {
public:
    enum class State {
        Off,
        Live,
        Paused,
    };

    enum class Outgoing {
        Off,
        Screen,
        ScreenWithAudio,
    };

    void start(bool audio, bool capture_paused)
    {
        state_ = capture_paused ? State::Paused : State::Live;
        audio_ = audio;
    }

    [[nodiscard]] bool stop()
    {
        const bool was_on = active();
        state_ = State::Off;
        audio_ = false;
        return was_on;
    }

    [[nodiscard]] bool follow_capture(bool paused)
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

    [[nodiscard]] bool active() const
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

    [[nodiscard]] bool paused() const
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

    [[nodiscard]] Outgoing outgoing() const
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

    [[nodiscard]] State state() const { return state_; }

private:
    State state_ = State::Off;
    bool audio_ = false;
};

}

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

    void start(bool audio, bool capture_paused);

    [[nodiscard]] bool stop();

    [[nodiscard]] bool follow_capture(bool paused);

    [[nodiscard]] bool active() const;

    [[nodiscard]] bool paused() const;

    [[nodiscard]] Outgoing outgoing() const;

    [[nodiscard]] State state() const;

private:
    State state_ = State::Off;
    bool audio_ = false;
};

}

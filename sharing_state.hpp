#pragma once

#include "config.hpp"

#include <span>
#include <vector>

namespace driscord::media {

    [[nodiscard]] std::vector<stream_defaults::ScreenResolution> fitting_screen_resolutions(int width, int height);
    [[nodiscard]] std::span<const int> screen_frame_rates(int width, int height);
    [[nodiscard]] int normalized_screen_fps(int width, int height, int fps);

    class SharingState final {
    public:
        enum class State
        {
            Off,
            Live,
            Paused,
        };

        enum class Outgoing
        {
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
        enum class Phase
        {
            Off,
            Screen,
            PausedScreen,
            ScreenWithAudio,
            PausedScreenWithAudio,
        };
        Phase phase_ = Phase::Off;
    };

} // namespace driscord::media

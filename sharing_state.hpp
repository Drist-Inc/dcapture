#pragma once

namespace driscord::media {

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

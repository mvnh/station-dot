#pragma once

#include "hardware/ihardware.hpp"

#include <string>
#include <vector>

namespace dot_station::hardware {

class FakeHardware : public IHardware {
public:
    bool set_led(LedState state) override {
        led_history.push_back(state);
        return true;
    }
    bool is_muted() const override { return muted; }
    bool play_wav(std::string_view wav_bytes) override {
        played_wavs.emplace_back(wav_bytes);
        return true;
    }
    void stop_playback() override { ++stop_count; }
    bool trigger_listening() override {
        if (muted) return false;
        ++trigger_listening_count;
        return true;
    }

    std::vector<LedState> led_history;
    std::vector<std::string> played_wavs;
    bool muted = false;
    int stop_count = 0;
    int trigger_listening_count = 0;
};

} // namespace dot_station::hardware

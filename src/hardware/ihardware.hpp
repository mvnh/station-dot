#pragma once

#include <string_view>

namespace dot_station::hardware {

enum class LedState { Off, Listening, WaitingForDot, Speaking, Unread, Error };

class IHardware {
public:
    virtual ~IHardware() = default;
    virtual bool set_led(LedState state) = 0;
    virtual bool is_muted() const = 0;
    virtual bool play_wav(std::string_view wav_bytes) = 0;
    virtual void stop_playback() = 0;
    virtual bool trigger_listening() { return false; }
};

} // namespace dot_station::hardware

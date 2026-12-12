#pragma once

#ifdef __linux__

#include "core/logger.hpp"
#include "hardware/double_tap_detector.hpp"
#include "hardware/ihardware.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <sys/types.h>

namespace dot_station::hardware {

class PlumAdapter : public IHardware {
public:
    explicit PlumAdapter(core::Logger& logger, int double_tap_window_ms = 400,
                         std::string led_root = "/sys/class/leds", std::string aplay_path = "/usr/bin/aplay");
    ~PlumAdapter() override;

    bool set_led(LedState state) override;
    bool is_muted() const override;
    bool play_wav(std::string_view wav_bytes) override;
    void stop_playback() override;
    void poll_input_events(const std::function<void()>& on_double_tap,
                           const std::function<bool()>& stop_requested);

private:
    core::Logger& logger_;
    DoubleTapDetector double_tap_;
    std::string led_root_;
    std::string aplay_path_;
    std::atomic<bool> muted_{false};
    std::mutex playback_mutex_;
    std::mutex pid_mutex_;
    pid_t pid_ = -1;
};

} // namespace dot_station::hardware

#endif // __linux__

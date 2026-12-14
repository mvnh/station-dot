#pragma once

#ifdef __linux__

#include "core/logger.hpp"
#include "hardware/double_tap_detector.hpp"
#include "hardware/ihardware.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <thread>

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
    bool trigger_listening() override;
    void poll_input_events(const std::function<void()>& on_double_tap,
                           const std::function<bool()>& stop_requested);

private:
    using RingRgb = std::array<std::array<int, 3>, 3>;
    bool write_leds(const RingRgb& rings, bool restore_trigger = false);
    void animate_leds();

    core::Logger& logger_;
    DoubleTapDetector double_tap_;
    std::string led_root_;
    std::string aplay_path_;
    std::atomic<bool> muted_{false};
    std::mutex led_mutex_;
    std::condition_variable led_cv_;
    LedState current_led_ = LedState::Off;
    bool led_stop_ = false;
    std::thread led_thread_;
    std::mutex playback_mutex_;
    std::mutex trigger_mutex_;
    std::mutex pid_mutex_;
    pid_t pid_ = -1;
};

} // namespace dot_station::hardware

#endif // __linux__

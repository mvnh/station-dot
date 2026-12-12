#include "hardware/double_tap_detector.hpp"

namespace dot_station::hardware {

DoubleTapDetector::DoubleTapDetector(int window_ms) : window_ms_(window_ms) {}

bool DoubleTapDetector::on_tap(std::int64_t now_ms) {
    if (last_tap_ms_ && now_ms >= *last_tap_ms_ && window_ms_ >= 0 &&
        static_cast<std::uint64_t>(now_ms) - static_cast<std::uint64_t>(*last_tap_ms_) <=
            static_cast<std::uint64_t>(window_ms_)) {
        last_tap_ms_.reset();
        return true;
    }
    last_tap_ms_ = now_ms;
    return false;
}

} // namespace dot_station::hardware

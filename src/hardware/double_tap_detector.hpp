#pragma once

#include <cstdint>
#include <optional>

namespace dot_station::hardware {

class DoubleTapDetector {
public:
    explicit DoubleTapDetector(int window_ms = 400);
    bool on_tap(std::int64_t now_ms);

private:
    int window_ms_;
    std::optional<std::int64_t> last_tap_ms_;
};

} // namespace dot_station::hardware

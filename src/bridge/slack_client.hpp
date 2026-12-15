#pragma once

#include "bridge/slack_protocol.hpp"
#include "bridge/slack_transport.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"

#include <atomic>
#include <cstdint>
#include <functional>

namespace dot_station::bridge {

using SegmentCallback = std::function<void(const SpokenSegment&)>;
using SleepFn = std::function<void(int ms)>;
using NowMsFn = std::function<std::int64_t()>;

class SlackClient {
public:
    SlackClient(core::Config config,
                core::Logger& logger,
                ISlackTransport& transport,
                SleepFn sleep_fn = {},
                int ping_interval_ms = 25000,
                int pong_timeout_ms = 15000,
                NowMsFn now_ms_fn = {});

    AuthTestResult auth_test();
    PostMessageResult post_message(std::string_view text, std::string_view thread_ts = {});
    HistoryResult fetch_history(std::string_view oldest_ts, int limit = 20);
    void run_socket_loop(const SegmentCallback& on_segment,
                         const std::atomic<bool>& stop_requested);

private:
    core::Config config_;
    core::Logger& logger_;
    ISlackTransport& transport_;
    SleepFn sleep_fn_;
    int ping_interval_ms_;
    int pong_timeout_ms_;
    NowMsFn now_ms_fn_;
};

} // namespace dot_station::bridge

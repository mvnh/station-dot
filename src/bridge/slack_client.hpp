#pragma once

#include "bridge/slack_protocol.hpp"
#include "bridge/slack_transport.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"

#include <atomic>
#include <functional>

namespace dot_station::bridge {

using SegmentCallback = std::function<void(const SpokenSegment&)>;
using SleepFn = std::function<void(int ms)>;

class SlackClient {
public:
    SlackClient(core::Config config,
                core::Logger& logger,
                ISlackTransport& transport,
                SleepFn sleep_fn = {});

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
};

} // namespace dot_station::bridge

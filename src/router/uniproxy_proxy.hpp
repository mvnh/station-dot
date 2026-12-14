#pragma once

#include "bridge/slack_transport.hpp"
#include "core/logger.hpp"
#include "router/intent_router.hpp"
#include "voice/speech_client.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace dot_station::router {

struct ProxyFrame {
    bridge::WsFrameOpcode opcode = bridge::WsFrameOpcode::Text;
    std::string payload;
};

// One sender and one receiver may operate concurrently. close() interrupts both.
class IProxyWsLink {
public:
    virtual ~IProxyWsLink() = default;
    virtual bool send_frame(const ProxyFrame& frame) = 0;
    virtual bridge::WsRecvResult recv_frame() = 0;
    virtual void close() = 0;
};

using UpstreamDialer = std::function<std::unique_ptr<IProxyWsLink>(std::string_view request_path)>;
using UtteranceCallback = std::function<void(const RouteDecision& decision)>;
using BusyCheck = std::function<bool()>;
using FollowUpCheck = std::function<bool()>;
using AwaitingDotCheck = std::function<bool()>;
using HasUnreadCheck = std::function<bool()>;
using AliceActivityCallback = std::function<void()>;

class UniproxyProxy {
public:
    UniproxyProxy(std::uint16_t listen_port, IntentRouter& router, core::Logger& logger,
                  UpstreamDialer upstream_dialer, UtteranceCallback on_utterance = {},
                  bool suppress_dot_responses = false, BusyCheck is_busy = {},
                  FollowUpCheck is_in_follow_up = {}, AwaitingDotCheck is_awaiting_dot = {},
                  HasUnreadCheck has_unread = {}, AliceActivityCallback on_alice_activity = {});
    ~UniproxyProxy();

    bool start();
    std::uint16_t bound_port() const noexcept;
    void run(const std::atomic<bool>& stop_requested);
    void stop();
    voice::TtsResult synthesize_tts(std::string_view text, std::string_view voice = "zahar",
                                    int timeout_ms = 15000, int chunk_idle_ms = 400);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

UpstreamDialer make_mbedtls_upstream_dialer(std::string upstream_wss_url,
                                           std::string ca_bundle_path,
                                           core::Logger& logger);

} // namespace dot_station::router

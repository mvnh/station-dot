#include "bridge/slack_client.hpp"

#include <chrono>
#include <thread>
#include <utility>

namespace dot_station::bridge {
namespace {

std::string http_error(const HttpResponse& response) {
    return response.error.empty() ? "HTTP status " + std::to_string(response.status_code) : response.error;
}

} // namespace

SlackClient::SlackClient(core::Config config, core::Logger& logger,
                          ISlackTransport& transport, SleepFn sleep_fn,
                          int ping_interval_ms, int pong_timeout_ms, NowMsFn now_ms_fn)
    : config_(std::move(config)), logger_(logger), transport_(transport), sleep_fn_(std::move(sleep_fn)),
      ping_interval_ms_(ping_interval_ms), pong_timeout_ms_(pong_timeout_ms), now_ms_fn_(std::move(now_ms_fn)) {
    if (!sleep_fn_) {
        sleep_fn_ = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    }
    if (!now_ms_fn_) {
        now_ms_fn_ = [] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        };
    }
}

AuthTestResult SlackClient::auth_test() {
    const auto response = transport_.post_json("https://slack.com/api/auth.test", config_.slack_bot_token, "{}");
    if (!response.ok()) return {false, {}, {}, http_error(response)};
    return parse_auth_test_response(response.body);
}

PostMessageResult SlackClient::post_message(std::string_view text, std::string_view thread_ts) {
    const auto response = transport_.post_json("https://slack.com/api/chat.postMessage", config_.slack_bot_token,
                                             build_post_message_body(config_.channel_id, text, thread_ts));
    if (!response.ok()) return {false, {}, http_error(response)};
    return parse_post_message_response(response.body);
}

HistoryResult SlackClient::fetch_history(std::string_view oldest_ts, int limit) {
    const auto response = transport_.post_json("https://slack.com/api/conversations.history", config_.slack_bot_token,
                                             build_history_body(config_.channel_id, oldest_ts, limit));
    if (!response.ok()) return {false, {}, http_error(response)};
    return parse_history_response(response.body, config_.channel_id, oldest_ts);
}

void SlackClient::run_socket_loop(const SegmentCallback& on_segment,
                                   const std::atomic<bool>& stop_requested) {
    ResponseAssembler assembler(config_.channel_id, config_.dot_bot_id);
    int attempt = 0;
    const auto backoff = [&] {
        if (!stop_requested.load()) {
            sleep_fn_(compute_backoff_ms(attempt, 0));
            // The backoff exponent is capped at sixteen; avoid overflowing on long outages.
            if (attempt < 16) ++attempt;
        }
    };
    while (!stop_requested.load()) {
        const auto response = transport_.post_json("https://slack.com/api/apps.connections.open",
                                                 config_.slack_app_token, "{}");
        const auto open = response.ok() ? parse_connections_open_response(response.body)
                                        : OpenConnectionResult{false, {}, http_error(response)};
        if (!open.ok) {
            logger_.error("slack", "connections.open failed: " + open.error);
            backoff();
            continue;
        }
        if (stop_requested.load()) break;
        auto session = transport_.connect_websocket(open.wss_url);
        if (!session) {
            logger_.warn("slack", "WebSocket connection failed");
            backoff();
            continue;
        }
        bool clean_disconnect = false;
        auto last_rx_ms = now_ms_fn_();
        std::int64_t ping_sent_ms = 0;
        bool ping_pending = false;
        while (!stop_requested.load()) {
            const auto received = session->recv_frame();
            if (received.status == WsRecvStatus::Timeout) {
                const auto now = now_ms_fn_();
                if (!ping_pending && (now - last_rx_ms >= ping_interval_ms_)) {
                    if (!session->send_ping("keepalive")) {
                        logger_.warn("slack", "Socket Mode ping failed; reconnecting");
                        break;
                    }
                    ping_pending = true;
                    ping_sent_ms = now;
                } else if (ping_pending && (now - ping_sent_ms >= pong_timeout_ms_)) {
                    logger_.warn("slack", "Socket Mode heartbeat timed out; reconnecting");
                    break;
                }
                continue;
            }
            if (received.status == WsRecvStatus::Closed) break;
            last_rx_ms = now_ms_fn_();
            ping_pending = false;
            const auto& frame = received.frame;
            if (frame.opcode == WsFrameOpcode::Ping) {
                if (!session->send_pong(frame.payload)) break;
            } else if (frame.opcode == WsFrameOpcode::Close) {
                break;
            } else if (frame.opcode == WsFrameOpcode::Text) {
                const auto env = parse_socket_envelope(frame.payload);
                if (!env) continue;
                if (!env->envelope_id.empty()) {
                    if (!session->send_text(build_ack_payload(env->envelope_id))) break;
                }
                if (env->kind == EnvelopeKind::Hello) {
                    attempt = 0;
                    logger_.info("slack", "Socket Mode connected");
                } else if (env->kind == EnvelopeKind::Disconnect) {
                    logger_.info("slack", "Socket Mode disconnect: " + env->disconnect_reason);
                    attempt = 0;
                    clean_disconnect = true;
                    break;
                } else if (env->kind == EnvelopeKind::EventsApi && env->message) {
                    if (const auto segment = assembler.on_event(*env->message); segment && on_segment) {
                        on_segment(*segment);
                    }
                }
            }
        }
        if (!stop_requested.load() && !clean_disconnect) {
            logger_.info("slack", "Socket Mode connection closed; reconnecting");
        }
        session->close();
        if (!clean_disconnect) backoff();
    }
}

} // namespace dot_station::bridge

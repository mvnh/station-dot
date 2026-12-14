#pragma once

#include "bridge/response_assembler.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dot_station::bridge {

enum class EnvelopeKind { Unknown, Hello, Disconnect, EventsApi };

struct SocketEnvelope {
    EnvelopeKind kind = EnvelopeKind::Unknown;
    std::string envelope_id;
    std::optional<SlackMessageEvent> message;
    std::string disconnect_reason;
};

struct OpenConnectionResult {
    bool ok = false;
    std::string wss_url;
    std::string error;
};

struct PostMessageResult {
    bool ok = false;
    std::string ts;
    std::string error;
};

struct AuthTestResult {
    bool ok = false;
    std::string bot_id;
    std::string user_id;
    std::string error;
};

struct HistoryResult {
    bool ok = false;
    std::vector<SlackMessageEvent> messages; // Chronological, oldest first.
    std::string error;
};

std::optional<SocketEnvelope> parse_socket_envelope(std::string_view json_text);
std::string build_ack_payload(std::string_view envelope_id);
std::string build_post_message_body(std::string_view channel_id,
                                    std::string_view text,
                                    std::string_view thread_ts = {});
OpenConnectionResult parse_connections_open_response(std::string_view json_text);
PostMessageResult parse_post_message_response(std::string_view json_text);
AuthTestResult parse_auth_test_response(std::string_view json_text);
std::string build_history_body(std::string_view channel_id, std::string_view oldest_ts,
                               int limit = 20);
HistoryResult parse_history_response(std::string_view json_text, std::string_view channel_id,
                                      std::string_view oldest_ts = {});

// Cap base_ms * 2^min(max(attempt, 0), 16) at max_ms, then apply ±25% jitter.
int compute_backoff_ms(int attempt, int jitter_percent, int base_ms = 1000, int max_ms = 60000);

} // namespace dot_station::bridge

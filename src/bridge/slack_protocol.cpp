#include "bridge/slack_protocol.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>

#include <nlohmann/json.hpp>

namespace dot_station::bridge {
namespace {

using Json = nlohmann::json;

std::string string_field(const Json& object, const char* key) {
    const auto field = object.find(key);
    return field != object.end() && field->is_string() ? field->get<std::string>() : std::string{};
}

std::string nonempty_field_or(const Json& outer, const Json& inner, const char* key) {
    auto value = string_field(outer, key);
    return value.empty() ? string_field(inner, key) : value;
}

bool response_ok(const Json& response) {
    if (!response.is_object()) return false;
    const auto ok = response.find("ok");
    return ok != response.end() && ok->is_boolean() && ok->get<bool>();
}

std::string response_error(const Json& response) {
    auto error = string_field(response, "error");
    return error.empty() ? "Invalid Slack Web API response" : error;
}

} // namespace

std::optional<SocketEnvelope> parse_socket_envelope(std::string_view json_text) {
    const auto json = Json::parse(json_text, nullptr, false);
    if (!json.is_object()) return std::nullopt;

    SocketEnvelope envelope;
    envelope.envelope_id = string_field(json, "envelope_id");
    const auto type = string_field(json, "type");
    if (type == "hello") {
        envelope.kind = EnvelopeKind::Hello;
    } else if (type == "disconnect") {
        envelope.kind = EnvelopeKind::Disconnect;
        envelope.disconnect_reason = string_field(json, "reason");
    } else if (type == "events_api") {
        envelope.kind = EnvelopeKind::EventsApi;
        const auto payload = json.find("payload");
        if (payload == json.end() || !payload->is_object()) return envelope;
        const auto event = payload->find("event");
        if (event == payload->end() || !event->is_object() || string_field(*event, "type") != "message") {
            return envelope;
        }

        SlackMessageEvent message;
        message.event_id = string_field(*payload, "event_id");
        message.channel = string_field(*event, "channel");
        message.subtype = string_field(*event, "subtype");
        message.ts = string_field(*event, "ts");
        const auto inner = event->find("message");
        if (inner != event->end() && inner->is_object()) {
            message.inner_ts = string_field(*inner, "ts");
            message.bot_id = nonempty_field_or(*event, *inner, "bot_id");
            message.user = nonempty_field_or(*event, *inner, "user");
            message.thread_ts = nonempty_field_or(*event, *inner, "thread_ts");
            const auto text = event->find("text");
            message.text = text != event->end() && text->is_string()
                               ? text->get<std::string>() : string_field(*inner, "text");
        } else {
            message.bot_id = string_field(*event, "bot_id");
            message.user = string_field(*event, "user");
            message.thread_ts = string_field(*event, "thread_ts");
            message.text = string_field(*event, "text");
        }
        envelope.message = std::move(message);
    }
    return envelope;
}

std::string build_ack_payload(std::string_view envelope_id) {
    return Json{{"envelope_id", envelope_id}}.dump();
}

std::string build_post_message_body(std::string_view channel_id, std::string_view text,
                                    std::string_view thread_ts) {
    Json body{{"channel", channel_id}, {"text", text}};
    if (!thread_ts.empty()) body["thread_ts"] = thread_ts;
    return body.dump();
}

OpenConnectionResult parse_connections_open_response(std::string_view json_text) {
    const auto json = Json::parse(json_text, nullptr, false);
    const auto url = string_field(json, "url");
    if (!response_ok(json) || !url.starts_with("wss://")) {
        return {false, {}, response_error(json)};
    }
    return {true, url, {}};
}

PostMessageResult parse_post_message_response(std::string_view json_text) {
    const auto json = Json::parse(json_text, nullptr, false);
    const auto ts = string_field(json, "ts");
    if (!response_ok(json) || ts.empty()) return {false, {}, response_error(json)};
    return {true, ts, {}};
}

AuthTestResult parse_auth_test_response(std::string_view json_text) {
    const auto json = Json::parse(json_text, nullptr, false);
    if (!response_ok(json)) return {false, {}, {}, response_error(json)};
    return {true, string_field(json, "bot_id"), string_field(json, "user_id"), {}};
}

std::string build_history_body(std::string_view channel_id, std::string_view oldest_ts, int limit) {
    return Json{{"channel", channel_id}, {"oldest", oldest_ts}, {"inclusive", false}, {"limit", limit}}.dump();
}

HistoryResult parse_history_response(std::string_view json_text, std::string_view channel_id,
                                      std::string_view oldest_ts) {
    const auto json = Json::parse(json_text, nullptr, false);
    if (!response_ok(json)) return {false, {}, response_error(json)};
    const auto messages = json.find("messages");
    if (messages == json.end() || !messages->is_array()) return {false, {}, response_error(json)};
    HistoryResult result{true, {}, {}};
    for (const auto& value : *messages) {
        if (!value.is_object()) continue;
        SlackMessageEvent message;
        message.channel = channel_id;
        message.ts = string_field(value, "ts");
        if (!oldest_ts.empty() && message.ts == oldest_ts) continue;
        message.text = string_field(value, "text");
        message.bot_id = string_field(value, "bot_id");
        message.user = string_field(value, "user");
        message.subtype = string_field(value, "subtype");
        message.thread_ts = string_field(value, "thread_ts");
        result.messages.push_back(std::move(message));
    }
    std::reverse(result.messages.begin(), result.messages.end());
    return result;
}

int compute_backoff_ms(int attempt, int jitter_percent, int base_ms, int max_ms) {
    const auto exponential = static_cast<std::int64_t>(base_ms) * (std::int64_t{1} << std::clamp(attempt, 0, 16));
    const auto capped = std::min(exponential, static_cast<std::int64_t>(max_ms));
    const auto jittered = capped * (100 + std::clamp(jitter_percent, -25, 25)) / 100;
    return static_cast<int>(std::clamp(jittered, std::int64_t{100},
                                     static_cast<std::int64_t>(std::numeric_limits<int>::max())));
}

} // namespace dot_station::bridge

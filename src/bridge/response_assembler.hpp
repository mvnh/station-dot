#pragma once

#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace dot_station::bridge {

struct SlackMessageEvent {
    std::string event_id;
    std::string channel;
    std::string subtype; // Empty for normal messages, "message_changed" for edits.
    std::string bot_id;
    std::string user;
    std::string ts;
    std::string inner_ts; // Original message timestamp on message_changed.
    std::string thread_ts;
    std::string text;
};

struct SpokenSegment {
    std::string channel;
    std::string message_ts;
    std::string thread_ts;
    std::string text;
    bool is_delta = false;
    bool is_interim = false;
};

class ResponseAssembler {
public:
    ResponseAssembler(std::string channel_id,
                      std::string dot_bot_id,
                      std::size_t max_tracked_messages = 256);

    std::optional<SpokenSegment> on_event(const SlackMessageEvent& event);

private:
    void track_message(const std::string& ts, const std::string& text);

    std::string channel_id_;
    std::string dot_bot_id_;
    std::size_t max_tracked_messages_;
    std::size_t max_seen_events_;
    std::unordered_map<std::string, std::string> messages_;
    std::deque<std::string> message_order_;
    std::unordered_set<std::string> seen_events_;
    std::deque<std::string> event_order_;
};

} // namespace dot_station::bridge

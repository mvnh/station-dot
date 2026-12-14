#include "bridge/response_assembler.hpp"

#include "bridge/text_cleaner.hpp"

#include <limits>
#include <string_view>
#include <utility>

namespace dot_station::bridge {

ResponseAssembler::ResponseAssembler(std::string channel_id,
                                     std::string dot_bot_id,
                                     std::size_t max_tracked_messages)
    : channel_id_(std::move(channel_id)),
      dot_bot_id_(std::move(dot_bot_id)),
      max_tracked_messages_(max_tracked_messages),
      max_seen_events_(max_tracked_messages > std::numeric_limits<std::size_t>::max() / 2
                           ? std::numeric_limits<std::size_t>::max()
                           : max_tracked_messages * 2) {}

void ResponseAssembler::track_message(const std::string& ts, const std::string& text) {
    messages_.emplace(ts, text);
    message_order_.push_back(ts);
    if (messages_.size() > max_tracked_messages_) {
        messages_.erase(message_order_.front());
        message_order_.pop_front();
    }
}

std::optional<SpokenSegment> ResponseAssembler::on_event(const SlackMessageEvent& event) {
    if (channel_id_.empty() || dot_bot_id_.empty() || event.channel != channel_id_ ||
        event.bot_id != dot_bot_id_) {
        return std::nullopt;
    }

    if (!event.event_id.empty()) {
        if (!seen_events_.insert(event.event_id).second) return std::nullopt;
        event_order_.push_back(event.event_id);
        if (seen_events_.size() > max_seen_events_) {
            seen_events_.erase(event_order_.front());
            event_order_.pop_front();
        }
    }

    if (event.subtype.empty()) {
        if (event.ts.empty() || messages_.contains(event.ts)) return std::nullopt;
        const bool is_interim = is_interim_status(event.text);
        const auto cleaned = clean_for_speech(event.text);
        if (cleaned.empty()) return std::nullopt;
        track_message(event.ts, cleaned);
        return SpokenSegment{event.channel, event.ts, event.thread_ts, cleaned, false, is_interim};
    }

    if (event.subtype == "message_changed") {
        const auto& key_ts = event.inner_ts.empty() ? event.ts : event.inner_ts;
        if (key_ts.empty()) return std::nullopt;
        const bool is_interim = is_interim_status(event.text);
        const auto cleaned = clean_for_speech(event.text);
        if (cleaned.empty()) return std::nullopt;
        const auto found = messages_.find(key_ts);
        if (found == messages_.end()) {
            track_message(key_ts, cleaned);
            return SpokenSegment{event.channel, key_ts, event.thread_ts, cleaned, false, is_interim};
        }

        auto& previous = found->second;
        if (cleaned == previous) return std::nullopt;
        if (cleaned.size() > previous.size() && cleaned.starts_with(previous)) {
            auto suffix = std::string_view(cleaned).substr(previous.size());
            const auto first = suffix.find_first_not_of(" \t\r\n");
            suffix = first == std::string_view::npos ? std::string_view{} : suffix.substr(first);
            const auto last = suffix.find_last_not_of(" \t\r\n");
            if (last != std::string_view::npos) suffix = suffix.substr(0, last + 1);
            previous = cleaned;
            if (suffix.empty()) return std::nullopt;
            return SpokenSegment{event.channel, key_ts, event.thread_ts, std::string(suffix), true, is_interim};
        }
        previous = cleaned;
    }
    return std::nullopt;
}

} // namespace dot_station::bridge

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dot_station::notification {

struct NotificationItem {
    std::string event_id;
    std::string channel;
    std::string ts;
    std::string thread_ts;
    std::string text;
    std::int64_t created_ms = 0;
};

bool is_ts_newer(std::string_view candidate, std::string_view current);

class Queue {
public:
    explicit Queue(std::string state_path, std::size_t max_items = 64,
                   std::size_t max_seen_keys = 512);

    // Missing, corrupt, or outdated state leaves the queue empty and returns false.
    bool load();
    bool enqueue(NotificationItem item);
    std::optional<NotificationItem> peek() const;
    std::optional<NotificationItem> pop();
    std::vector<NotificationItem> drain_all();
    // Clearing pending items retains the cursor and deduplication history.
    void clear();
    bool advance_last_seen_ts(std::string_view ts);

    std::size_t size() const noexcept;
    bool empty() const noexcept;
    std::string_view last_seen_ts() const noexcept;

private:
    void save() const;

    std::string state_path_;
    std::size_t max_items_;
    std::size_t max_seen_keys_;
    std::deque<NotificationItem> items_;
    std::deque<std::string> seen_msg_keys_;
    std::deque<std::string> seen_event_ids_;
    std::string last_seen_ts_;
};

} // namespace dot_station::notification

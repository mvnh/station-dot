#include "notification/queue.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

namespace dot_station::notification {
namespace {

using Json = nlohmann::json;
using Timestamp = std::pair<std::uint64_t, std::uint64_t>;

std::optional<Timestamp> parse_ts(std::string_view ts) {
    const auto dot = ts.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 == ts.size()) return std::nullopt;
    Timestamp result;
    const auto seconds = ts.substr(0, dot);
    const auto digits = [](std::string_view value) {
        return std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; });
    };
    if (!digits(seconds) || !digits(ts.substr(dot + 1))) return std::nullopt;
    // Fractional digits are left-padded to six places (or truncated beyond six).
    const auto fraction = ts.substr(dot + 1, 6);
    const auto sec = std::from_chars(seconds.data(), seconds.data() + seconds.size(), result.first);
    const auto usec = std::from_chars(fraction.data(), fraction.data() + fraction.size(), result.second);
    if (sec.ec != std::errc{} || usec.ec != std::errc{}) return std::nullopt;
    return result;
}

bool contains(const std::deque<std::string>& keys, const std::string& key) {
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

void remember(std::deque<std::string>& keys, std::string key, std::size_t capacity) {
    if (capacity == 0 || key.empty() || contains(keys, key)) return;
    keys.push_back(std::move(key));
    while (keys.size() > capacity) keys.pop_front();
}

bool load_keys(const Json& values, std::deque<std::string>& keys, std::size_t capacity) {
    if (!values.is_array()) return false;
    for (const auto& value : values) {
        if (!value.is_string() || value.get_ref<const std::string&>().empty()) return false;
        remember(keys, value.get<std::string>(), capacity);
    }
    return true;
}

int sync_fd(int fd) {
    int result;
    do { result = ::fsync(fd); } while (result < 0 && errno == EINTR);
    return result;
}

} // namespace

bool is_ts_newer(std::string_view candidate, std::string_view current) {
    const auto next = parse_ts(candidate);
    if (!next) return false;
    const auto previous = parse_ts(current);
    return !previous || *next > *previous;
}

Queue::Queue(std::string state_path, std::size_t max_items, std::size_t max_seen_keys)
    : state_path_(std::move(state_path)), max_items_(max_items), max_seen_keys_(max_seen_keys) {}

bool Queue::load() {
    items_.clear();
    seen_msg_keys_.clear();
    seen_event_ids_.clear();
    last_seen_ts_.clear();
    try {
        std::ifstream input(state_path_);
        if (!input) return false;
        const auto state = Json::parse(input, nullptr, false);
        if (!state.is_object() || !state.at("version").is_number_integer() || state.at("version") != 1 ||
            !state.at("last_seen_ts").is_string() || !state.at("items").is_array()) return false;

        Queue loaded(state_path_, max_items_, max_seen_keys_);
        loaded.last_seen_ts_ = state.at("last_seen_ts").get<std::string>();
        if (!loaded.last_seen_ts_.empty() && !parse_ts(loaded.last_seen_ts_)) return false;
        for (const auto& value : state.at("items")) {
            NotificationItem item;
            item.event_id = value.at("event_id").get<std::string>();
            item.channel = value.at("channel").get<std::string>();
            item.ts = value.at("ts").get<std::string>();
            item.thread_ts = value.at("thread_ts").get<std::string>();
            item.text = value.at("text").get<std::string>();
            const auto& created = value.at("created_ms");
            if (!created.is_number_integer() ||
                (created.is_number_unsigned() && created.get<std::uint64_t>() >
                    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))) return false;
            item.created_ms = created.get<std::int64_t>();
            if (item.channel.empty() || item.ts.empty() || item.text.empty()) return false;
            loaded.items_.push_back(std::move(item));
            while (loaded.items_.size() > max_items_) loaded.items_.pop_front();
        }
        if (!load_keys(state.at("seen_msg_keys"), loaded.seen_msg_keys_, max_seen_keys_) ||
            !load_keys(state.at("seen_event_ids"), loaded.seen_event_ids_, max_seen_keys_)) return false;
        items_ = std::move(loaded.items_);
        seen_msg_keys_ = std::move(loaded.seen_msg_keys_);
        seen_event_ids_ = std::move(loaded.seen_event_ids_);
        last_seen_ts_ = std::move(loaded.last_seen_ts_);
        return true;
    } catch (const Json::exception&) {
        return false;
    } catch (const std::ios_base::failure&) {
        return false;
    }
}

bool Queue::enqueue(NotificationItem item) {
    if (item.text.empty() || item.channel.empty() || item.ts.empty()) return false;
    const auto key = item.channel + ":" + item.ts;
    if (contains(seen_msg_keys_, key) ||
        (!item.event_id.empty() && contains(seen_event_ids_, item.event_id))) return false;
    remember(seen_msg_keys_, key, max_seen_keys_);
    remember(seen_event_ids_, item.event_id, max_seen_keys_);
    if (is_ts_newer(item.ts, last_seen_ts_)) last_seen_ts_ = item.ts;
    items_.push_back(std::move(item));
    while (items_.size() > max_items_) items_.pop_front();
    save();
    return true;
}

std::optional<NotificationItem> Queue::peek() const {
    if (items_.empty()) return std::nullopt;
    return items_.front();
}

std::optional<NotificationItem> Queue::pop() {
    if (items_.empty()) return std::nullopt;
    auto item = std::move(items_.front());
    items_.pop_front();
    save();
    return item;
}

std::vector<NotificationItem> Queue::drain_all() {
    std::vector<NotificationItem> result;
    result.reserve(items_.size());
    while (!items_.empty()) {
        result.push_back(std::move(items_.front()));
        items_.pop_front();
    }
    save();
    return result;
}

void Queue::clear() {
    items_.clear();
    save();
}

bool Queue::advance_last_seen_ts(std::string_view ts) {
    if (!is_ts_newer(ts, last_seen_ts_)) return false;
    last_seen_ts_ = ts;
    save();
    return true;
}

std::size_t Queue::size() const noexcept { return items_.size(); }
bool Queue::empty() const noexcept { return items_.empty(); }
std::string_view Queue::last_seen_ts() const noexcept { return last_seen_ts_; }

void Queue::save() const {
    // Serialize before opening the temporary file so encoding errors cannot leave a partial write.
    std::string serialized;
    try {
        auto items = Json::array();
        for (const auto& item : items_) {
            items.push_back({{"event_id", item.event_id}, {"channel", item.channel}, {"ts", item.ts},
                             {"thread_ts", item.thread_ts}, {"text", item.text}, {"created_ms", item.created_ms}});
        }
        serialized = Json{{"version", 1}, {"last_seen_ts", last_seen_ts_}, {"items", items},
                          {"seen_msg_keys", seen_msg_keys_}, {"seen_event_ids", seen_event_ids_}}.dump();
    } catch (const Json::exception&) {
        return;
    }
    auto parent = std::filesystem::path(state_path_).parent_path();
    if (parent.empty()) parent = ".";
    std::error_code error;
    std::filesystem::create_directories(parent, error);
    if (error) return;
    const auto tmp_path = state_path_ + ".tmp";
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    std::size_t offset = 0;
    while (offset < serialized.size()) {
        const auto written = ::write(fd, serialized.data() + offset, serialized.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) break;
        offset += static_cast<std::size_t>(written);
    }
    const bool synced = offset == serialized.size() && sync_fd(fd) == 0;
    const bool closed = ::close(fd) == 0;
    if (!synced || !closed || ::rename(tmp_path.c_str(), state_path_.c_str()) != 0) {
        ::unlink(tmp_path.c_str());
        return;
    }
    const int dir_fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY);
    if (dir_fd >= 0) {
        sync_fd(dir_fd);
        ::close(dir_fd);
    }
}

} // namespace dot_station::notification

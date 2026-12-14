#include "notification/queue.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace dot_station::notification;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

class TempState {
public:
    TempState() {
        auto pattern = (std::filesystem::temp_directory_path() / "dot-notification-XXXXXX").string();
        const auto directory = ::mkdtemp(pattern.data());
        if (!directory) throw std::runtime_error("could not create temporary state directory");
        directory_ = directory;
    }
    ~TempState() {
        std::error_code error;
        std::filesystem::remove_all(directory_, error);
    }
    std::string path() const { return (directory_ / "nested" / "queue.json").string(); }

private:
    std::filesystem::path directory_;
};

NotificationItem item(std::string ts, std::string event_id = {}) {
    return {std::move(event_id), "C_TARGET", std::move(ts), "1699999999.000001", "Новый результат", 1700000000123};
}

void persists_atomically_and_reloads_fifo() {
    TempState state;
    const auto path = state.path();
    const auto first = item("1700000000.099999", "Ev1");
    const auto second = item("1700000000.100000", "Ev2");
    Queue queue(path);
    require(queue.empty() && !queue.peek() && !queue.pop(), "new queue must be empty");
    require(queue.enqueue(first) && queue.enqueue(second), "both notifications must enqueue");
    require(queue.size() == 2 && queue.peek()->ts == first.ts, "peek must preserve FIFO without removing items");
    require(!std::filesystem::exists(path + ".tmp"), "successful save must leave no temporary file");
    struct stat metadata {};
    require(::stat(path.c_str(), &metadata) == 0 && (metadata.st_mode & 0777) == 0600,
            "persisted notifications must be private to the owner");

    Queue restored(path);
    require(restored.load() && restored.size() == 2 && restored.last_seen_ts() == second.ts,
            "reload must restore FIFO size and timestamp cursor");
    const auto popped = restored.pop();
    require(popped && popped->event_id == first.event_id && popped->channel == first.channel &&
                popped->ts == first.ts && popped->thread_ts == first.thread_ts && popped->text == first.text &&
                popped->created_ms == first.created_ms, "all notification fields must survive persistence");
    Queue after_pop(path);
    require(after_pop.load() && after_pop.size() == 1 && after_pop.peek()->ts == second.ts,
            "pop must persist removal of only the front item");
    require(after_pop.enqueue(item("1700000001.000001", "Ev3")), "third notification must enqueue");
    const auto drained = after_pop.drain_all();
    require(drained.size() == 2 && drained[0].ts == second.ts && drained[1].event_id == "Ev3",
            "drain must return every pending item in FIFO order");
    Queue after_drain(path);
    require(after_drain.load() && after_drain.empty() && after_drain.last_seen_ts() == "1700000001.000001",
            "drain must persist an empty queue without resetting its cursor");
    require(after_drain.drain_all().empty() && !after_drain.pop(), "empty removals must be safe");
    require(after_drain.enqueue(item("1700000002.000001", "Ev4")), "fourth notification must enqueue");
    after_drain.clear();
    Queue after_clear(path);
    require(after_clear.load() && after_clear.empty() && after_clear.last_seen_ts() == "1700000002.000001",
            "clear must persist an empty queue and retain its cursor");
    require(!after_clear.enqueue(first) && !after_clear.enqueue(item("1700000003.000001", "Ev4")),
            "pop, drain, and clear must retain persisted message and event deduplication keys");
    require(!std::filesystem::exists(path + ".tmp"), "removals must also leave no temporary file");
}

void deduplicates_by_channel_ts_and_event_id() {
    TempState state;
    Queue queue(state.path());
    const auto first = item("1700000000.100000", "Ev1");
    require(queue.enqueue(first), "first notification must enqueue");
    require(!queue.enqueue(item(first.ts, "Ev2")), "duplicate channel/timestamp must reject a new event ID");
    require(!queue.enqueue(item("1700000001.100000", "Ev1")), "duplicate event ID must reject a new timestamp");
    Queue restored(state.path());
    require(restored.load(), "deduplication state must reload");
    require(!restored.enqueue(item(first.ts, "Ev3")), "channel/timestamp deduplication must survive reload");
    require(!restored.enqueue(item("1700000002.100000", "Ev1")), "event ID deduplication must survive reload");
    require(restored.enqueue(item("1700000001.100000", "Ev2")), "rejected duplicates must not reserve new keys");
    auto other_channel = item(first.ts);
    other_channel.channel = "C_OTHER";
    require(restored.enqueue(other_channel), "message deduplication must include channel");
    require(restored.enqueue(item("1700000003.100000")) && restored.enqueue(item("1700000004.100000")),
            "empty event IDs must not deduplicate unrelated messages");
    for (int field = 0; field < 3; ++field) {
        auto invalid = item("1700000005.100000", "Ev5");
        if (field == 0) invalid.channel.clear();
        if (field == 1) invalid.ts.clear();
        if (field == 2) invalid.text.clear();
        require(!restored.enqueue(invalid), "empty channel, timestamp, or text must be rejected");
    }
    require(restored.enqueue(item("1700000005.100000", "Ev5")), "invalid items must not reserve keys");

    // Both bounded histories evict FIFO, independently of pending item capacity.
    Queue bounded(state.path(), 2, 2);
    require(bounded.enqueue(item("1.000000", "B1")) && bounded.enqueue(item("2.000000", "B2")) &&
                bounded.enqueue(item("3.000000", "B3")), "bounded fixture must enqueue");
    require(bounded.size() == 2 && bounded.peek()->ts == "2.000000", "overflow must drop the oldest pending item");
    Queue bounded_reload(state.path(), 2, 2);
    require(bounded_reload.load() && bounded_reload.size() == 2, "bounded state must reload");
    require(!bounded_reload.enqueue(item("2.000000", "new")) &&
                !bounded_reload.enqueue(item("4.000000", "B2")), "recent message and event keys must remain tracked");
    require(bounded_reload.enqueue(item("1.000000", "B1")), "oldest message and event keys must both evict FIFO");
    Queue zero(state.path(), 0, 0);
    require(zero.enqueue(first) && zero.enqueue(first) && zero.empty() && zero.last_seen_ts() == first.ts,
            "zero capacity must retain only the monotonic cursor");
    Queue zero_reload(state.path(), 0, 0);
    require(zero_reload.load() && zero_reload.empty(), "zero-capacity state must reload safely");
}

void recovers_cleanly_from_corrupt_or_missing_state() {
    TempState state;
    Queue queue(state.path());
    require(!queue.load() && queue.empty() && queue.last_seen_ts().empty(), "missing state must load as empty");
    const std::vector<std::string> corrupt = {
        R"({"version":1,"items":[)", "[]", "null", "42", "{}",
        R"({"version":0,"last_seen_ts":"","items":[],"seen_msg_keys":[],"seen_event_ids":[]})",
        R"({"version":"1","last_seen_ts":"","items":[],"seen_msg_keys":[],"seen_event_ids":[]})",
        R"({"version":1,"last_seen_ts":42,"items":[],"seen_msg_keys":[],"seen_event_ids":[]})",
        R"({"version":1,"last_seen_ts":"bad","items":[],"seen_msg_keys":[],"seen_event_ids":[]})",
        R"({"version":1,"last_seen_ts":"","items":{},"seen_msg_keys":[],"seen_event_ids":[]})",
        R"({"version":1,"last_seen_ts":"","items":[],"seen_msg_keys":[42],"seen_event_ids":[]})",
        R"({"version":1,"last_seen_ts":"","items":[],"seen_msg_keys":[],"seen_event_ids":{}})",
        R"({"version":1,"last_seen_ts":"","items":[{"event_id":"Ev1","channel":"C_TARGET","ts":"1.000000","thread_ts":"","text":"ok","created_ms":0},{"text":42}],"seen_msg_keys":[],"seen_event_ids":[]})",
        R"({"version":1,"last_seen_ts":"","items":[{"event_id":"Ev1","channel":"C_TARGET","ts":"1.000000","thread_ts":"","text":"ok","created_ms":18446744073709551615}],"seen_msg_keys":[],"seen_event_ids":[]})"
    };
    for (const auto& text : corrupt) {
        require(queue.enqueue(item("1.000000", "Ev1")), "fixture must begin with nonempty in-memory state");
        {
            std::ofstream output(state.path(), std::ios::trunc);
            output << text;
            require(output.good(), "corrupt fixture must be written");
        }
        require(!queue.load() && queue.empty() && !queue.peek() && queue.last_seen_ts().empty(),
                "corrupt or outdated state must reset all state without throwing or partially loading");
    }
    require(queue.enqueue(item("1.000000", "Ev1")), "corrupt recovery must also reset deduplication keys");
    Queue recovered(state.path());
    require(recovered.load() && recovered.size() == 1, "a new enqueue must replace corrupt state with valid state");
    std::filesystem::remove(state.path());
    require(!queue.load() && queue.empty() && queue.last_seen_ts().empty(), "missing state must reset an existing queue");
}

void advances_last_seen_ts_monotonically() {
    TempState state;
    Queue queue(state.path());
    require(queue.advance_last_seen_ts("999999999.000000"), "initial valid timestamp must advance");
    require(queue.advance_last_seen_ts("1700000000.099999"), "seconds must compare numerically across digit widths");
    require(queue.advance_last_seen_ts("1700000000.100000"), "microseconds must compare without rounding");
    require(!queue.advance_last_seen_ts("1700000000.099999") &&
                !queue.advance_last_seen_ts("999999999.999999") &&
                !queue.advance_last_seen_ts("1700000000.100000"), "older or equal timestamps must not regress the cursor");
    for (const auto invalid : {"", "bad", "1", ".1", "1.", "1.-1", "1.000000x", "18446744073709551616.000000"}) {
        require(!queue.advance_last_seen_ts(invalid), "invalid or overflowing timestamps must not advance");
    }
    require(!is_ts_newer("1700000000.1000009", "1700000000.100000") &&
                !is_ts_newer("1700000000.1", "1700000000.000001") &&
                is_ts_newer("1700000000.2", "1700000000.000001"),
            "fractional digits must truncate or left-pad to six places");
    require(queue.empty(), "advancing the cursor must not enqueue an item");
    Queue restored(state.path());
    require(restored.load() && restored.last_seen_ts() == "1700000000.100000", "cursor-only advances must persist");
    require(restored.enqueue(item("1700000000.000001")) && restored.last_seen_ts() == "1700000000.100000",
            "enqueuing an older notification must not regress the cursor");
    require(restored.enqueue(item("1700000001.000000")) && restored.last_seen_ts() == "1700000001.000000",
            "enqueuing a newer notification must advance the cursor");
    Queue after_enqueue(state.path());
    require(after_enqueue.load() && after_enqueue.last_seen_ts() == "1700000001.000000",
            "enqueue cursor updates must persist");
}

} // namespace

int main() {
    struct Test { const char* name; void (*run)(); };
    const Test tests[] = {
        {"NotificationQueue.PersistsAtomicallyAndReloadsFifo", persists_atomically_and_reloads_fifo},
        {"NotificationQueue.DeduplicatesByChannelTsAndEventId", deduplicates_by_channel_ts_and_event_id},
        {"NotificationQueue.RecoversCleanlyFromCorruptOrMissingState", recovers_cleanly_from_corrupt_or_missing_state},
        {"NotificationQueue.AdvancesLastSeenTsMonotonically", advances_last_seen_ts_monotonically},
    };
    int failed = 0;
    for (const auto& test : tests) {
        try {
            test.run();
            std::cout << "[PASS] " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failed;
            std::cerr << "[FAIL] " << test.name << ": " << error.what() << '\n';
        }
    }
    std::cout << std::size(tests) << " tests, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}

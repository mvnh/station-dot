#pragma once

#include "bridge/response_assembler.hpp"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

namespace dot_station::conversation {

class SpeechQueue {
public:
    explicit SpeechQueue(std::size_t capacity = 32) : capacity_(capacity == 0 ? 1 : capacity) {}

    void push(bridge::SpokenSegment segment) {
        {
            std::lock_guard lock(mutex_);
            if (closed_) return;
            if (segments_.size() == capacity_) segments_.pop_front();
            segments_.push_back(std::move(segment));
        }
        ready_.notify_one();
    }

    std::optional<bridge::SpokenSegment> pop_wait() {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [&] { return closed_ || !segments_.empty(); });
        if (segments_.empty()) return std::nullopt;
        auto segment = std::move(segments_.front());
        segments_.pop_front();
        return segment;
    }

    void clear() {
        std::lock_guard lock(mutex_);
        segments_.clear();
    }

    void close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        ready_.notify_all();
    }

    std::size_t size() const {
        std::lock_guard lock(mutex_);
        return segments_.size();
    }

private:
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<bridge::SpokenSegment> segments_;
    bool closed_ = false;
};

} // namespace dot_station::conversation

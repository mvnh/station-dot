#pragma once

#include "bridge/response_assembler.hpp"
#include "hardware/ihardware.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace dot_station::conversation {

enum class DialogState {
    Idle,
    Listening,
    Transcribing,
    WaitingForDot,
    Speaking,
    FollowUpWindow,
    Error,
};

enum class TapAction {
    None,
    StartListening,
    StopSpeaking,
};

hardware::LedState led_for_state(DialogState state) noexcept;

class DialogFSM {
public:
    explicit DialogFSM(int follow_up_window_ms = 15000, int waiting_timeout_ms = 60000);

    DialogState state() const noexcept;
    std::string_view active_thread_ts() const noexcept;
    bool is_busy_with_dot() const noexcept;
    bool is_in_follow_up() const noexcept;
    bool is_awaiting_dot() const noexcept;

    TapAction on_double_tap(std::int64_t now_ms, bool muted);
    void on_awaiting_dot_task(std::int64_t now_ms);
    void on_waiting_for_dot(std::int64_t now_ms);
    void on_speech_posted(std::string_view posted_ts, std::int64_t now_ms = 0);
    bool on_dot_segment(const bridge::SpokenSegment& segment);
    void on_speaking_finished(std::int64_t now_ms);
    void on_tick(std::int64_t now_ms);
    void on_error();
    void reset_to_idle();

private:
    DialogState state_ = DialogState::Idle;
    std::string active_thread_ts_;
    int follow_up_window_ms_;
    std::int64_t follow_up_deadline_ms_ = 0;
    bool awaiting_dot_ = false;
    std::int64_t awaiting_dot_deadline_ms_ = 0;
    int waiting_timeout_ms_;
    std::int64_t waiting_deadline_ms_ = 0;
};

} // namespace dot_station::conversation

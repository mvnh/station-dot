#include "conversation/dialog_fsm.hpp"

namespace dot_station::conversation {

hardware::LedState led_for_state(DialogState state) noexcept {
    switch (state) {
    case DialogState::Idle: return hardware::LedState::Off;
    case DialogState::Listening:
    case DialogState::FollowUpWindow: return hardware::LedState::Listening;
    case DialogState::Transcribing:
    case DialogState::WaitingForDot: return hardware::LedState::WaitingForDot;
    case DialogState::Speaking: return hardware::LedState::Speaking;
    case DialogState::Error: return hardware::LedState::Error;
    }
    return hardware::LedState::Off;
}

DialogFSM::DialogFSM(int follow_up_window_ms, int waiting_timeout_ms)
    : follow_up_window_ms_(follow_up_window_ms), waiting_timeout_ms_(waiting_timeout_ms) {}

DialogState DialogFSM::state() const noexcept { return state_; }

std::string_view DialogFSM::active_thread_ts() const noexcept { return active_thread_ts_; }

bool DialogFSM::is_busy_with_dot() const noexcept {
    return state_ == DialogState::WaitingForDot || state_ == DialogState::Speaking;
}

bool DialogFSM::is_in_follow_up() const noexcept {
    return state_ == DialogState::FollowUpWindow && !active_thread_ts_.empty();
}

bool DialogFSM::is_awaiting_dot() const noexcept { return awaiting_dot_; }

TapAction DialogFSM::on_double_tap(std::int64_t /*now_ms*/, bool muted) {
    if (state_ == DialogState::Speaking) {
        state_ = DialogState::Idle;
        return TapAction::StopSpeaking;
    }
    if ((state_ == DialogState::Idle || state_ == DialogState::FollowUpWindow) && !muted) {
        state_ = DialogState::Listening;
        return TapAction::StartListening;
    }
    return TapAction::None;
}

void DialogFSM::on_awaiting_dot_task(std::int64_t now_ms) {
    state_ = DialogState::Listening;
    awaiting_dot_ = true;
    awaiting_dot_deadline_ms_ = now_ms + follow_up_window_ms_;
}

void DialogFSM::on_waiting_for_dot(std::int64_t now_ms) {
    awaiting_dot_ = false;
    awaiting_dot_deadline_ms_ = 0;
    state_ = DialogState::WaitingForDot;
    waiting_deadline_ms_ = now_ms + waiting_timeout_ms_;
}

void DialogFSM::on_speech_posted(std::string_view posted_ts, std::int64_t now_ms) {
    awaiting_dot_ = false;
    awaiting_dot_deadline_ms_ = 0;
    if (active_thread_ts_.empty() && !posted_ts.empty()) active_thread_ts_ = posted_ts;
    state_ = DialogState::WaitingForDot;
    if (now_ms > 0) waiting_deadline_ms_ = now_ms + waiting_timeout_ms_;
}

bool DialogFSM::on_dot_segment(const bridge::SpokenSegment& segment) {
    if (segment.text.empty()) return false;
    awaiting_dot_ = false;
    awaiting_dot_deadline_ms_ = 0;
    if (!segment.thread_ts.empty()) active_thread_ts_ = segment.thread_ts;
    else if (!segment.message_ts.empty()) active_thread_ts_ = segment.message_ts;
    state_ = DialogState::Speaking;
    waiting_deadline_ms_ = 0;
    return true;
}

void DialogFSM::on_speaking_finished(std::int64_t now_ms) {
    if (state_ == DialogState::Speaking) {
        state_ = DialogState::FollowUpWindow;
        follow_up_deadline_ms_ = now_ms + follow_up_window_ms_;
    }
}

void DialogFSM::on_tick(std::int64_t now_ms) {
    if (awaiting_dot_ && now_ms >= awaiting_dot_deadline_ms_) {
        awaiting_dot_ = false;
        awaiting_dot_deadline_ms_ = 0;
        state_ = DialogState::Idle;
    }
    if (state_ == DialogState::WaitingForDot && waiting_deadline_ms_ > 0 && now_ms >= waiting_deadline_ms_) {
        state_ = DialogState::Idle;
        active_thread_ts_.clear();
        waiting_deadline_ms_ = 0;
    }
    if (state_ == DialogState::FollowUpWindow && now_ms >= follow_up_deadline_ms_) {
        state_ = DialogState::Idle;
        active_thread_ts_.clear();
    }
}

void DialogFSM::on_error() {
    awaiting_dot_ = false;
    awaiting_dot_deadline_ms_ = 0;
    state_ = DialogState::Error;
    waiting_deadline_ms_ = 0;
}

void DialogFSM::reset_to_idle() {
    awaiting_dot_ = false;
    awaiting_dot_deadline_ms_ = 0;
    state_ = DialogState::Idle;
    active_thread_ts_.clear();
    waiting_deadline_ms_ = 0;
}

} // namespace dot_station::conversation

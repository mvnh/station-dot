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

DialogFSM::DialogFSM(int follow_up_window_ms) : follow_up_window_ms_(follow_up_window_ms) {}

DialogState DialogFSM::state() const noexcept { return state_; }

std::string_view DialogFSM::active_thread_ts() const noexcept { return active_thread_ts_; }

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

void DialogFSM::on_speech_posted(std::string_view posted_ts) {
    if (active_thread_ts_.empty() && !posted_ts.empty()) active_thread_ts_ = posted_ts;
    state_ = DialogState::WaitingForDot;
}

bool DialogFSM::on_dot_segment(const bridge::SpokenSegment& segment) {
    if (segment.text.empty()) return false;
    if (!segment.thread_ts.empty()) active_thread_ts_ = segment.thread_ts;
    state_ = DialogState::Speaking;
    return true;
}

void DialogFSM::on_speaking_finished(std::int64_t now_ms) {
    if (state_ == DialogState::Speaking) {
        state_ = DialogState::FollowUpWindow;
        follow_up_deadline_ms_ = now_ms + follow_up_window_ms_;
    }
}

void DialogFSM::on_tick(std::int64_t now_ms) {
    if (state_ == DialogState::FollowUpWindow && now_ms >= follow_up_deadline_ms_) {
        state_ = DialogState::Idle;
        active_thread_ts_.clear();
    }
}

void DialogFSM::on_error() { state_ = DialogState::Error; }

void DialogFSM::reset_to_idle() {
    state_ = DialogState::Idle;
    active_thread_ts_.clear();
}

} // namespace dot_station::conversation

#include "conversation/dialog_fsm.hpp"
#include "conversation/handoff_phrases.hpp"
#include "conversation/speech_queue.hpp"

#include <chrono>
#include <exception>
#include <functional>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace dot_station;
using conversation::DialogFSM;
using conversation::DialogState;
using conversation::TapAction;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void rotates_through_all_three_russian_phrases() {
    conversation::HandoffPhraseSelector selector;
    require(selector.next() == "С этим лучше справится Дот", "first handoff phrase must match");
    require(selector.next() == "Зову Дота на помощь", "second handoff phrase must match");
    require(selector.next() == "Передаю задачу Доту", "third handoff phrase must match");
    require(selector.next() == "С этим лучше справится Дот", "handoff phrases must wrap to the first");
}

void mute_blocks_start_listening_but_allows_interrupting_speech() {
    DialogFSM fsm;
    require(fsm.state() == DialogState::Idle, "dialog must start idle");
    require(fsm.on_double_tap(1000, true) == TapAction::None && fsm.state() == DialogState::Idle,
            "muted double tap must not start listening");
    bridge::SpokenSegment segment;
    segment.text = "Reply";
    require(fsm.on_dot_segment(segment) && fsm.state() == DialogState::Speaking,
            "nonempty Dot reply must start speaking");
    require(fsm.on_double_tap(1100, true) == TapAction::StopSpeaking && fsm.state() == DialogState::Idle,
            "muted double tap must still interrupt speech");
    fsm.on_speaking_finished(1200);
    require(fsm.state() == DialogState::Idle, "interrupted speech must not open follow-up window");
}

void tracks_multi_message_thread_and_expires_follow_up_window() {
    DialogFSM fsm;
    require(!fsm.is_in_follow_up(), "idle must not be a follow-up window");
    require(fsm.on_double_tap(1000, false) == TapAction::StartListening &&
            fsm.state() == DialogState::Listening, "unmuted double tap must start listening");
    fsm.on_speech_posted("1700000001.000100");
    require(fsm.state() == DialogState::WaitingForDot && fsm.active_thread_ts() == "1700000001.000100",
            "posted speech must establish the active thread");
    require(!fsm.is_in_follow_up(), "waiting with an active thread must not be a follow-up window");
    bridge::SpokenSegment first;
    first.thread_ts = "1700000001.000100";
    first.text = "First reply";
    require(fsm.on_dot_segment(first) && fsm.state() == DialogState::Speaking,
            "first reply must start speaking");
    require(!fsm.is_in_follow_up(), "speaking with an active thread must not be a follow-up window");
    fsm.on_speaking_finished(3000);
    require(fsm.state() == DialogState::FollowUpWindow && fsm.is_in_follow_up(),
            "first reply must open follow-up window with an active thread");
    bridge::SpokenSegment second = first;
    second.text = "Second reply";
    require(fsm.on_dot_segment(second) && fsm.state() == DialogState::Speaking &&
            fsm.active_thread_ts() == first.thread_ts, "second reply must keep the active thread");
    fsm.on_speaking_finished(5000);
    require(fsm.state() == DialogState::FollowUpWindow && fsm.is_in_follow_up(),
            "completion must reopen follow-up window");
    fsm.on_tick(19999);
    require(fsm.state() == DialogState::FollowUpWindow && fsm.is_in_follow_up() &&
            fsm.active_thread_ts() == first.thread_ts, "thread must survive until the 15 second follow-up deadline");
    fsm.on_tick(20000);
    require(fsm.state() == DialogState::Idle && !fsm.is_in_follow_up() && fsm.active_thread_ts().empty(),
            "15 second follow-up deadline must return idle and clear thread");

    first.thread_ts.clear();
    require(fsm.on_dot_segment(first), "unthreaded reply must still start speaking");
    fsm.on_speaking_finished(40000);
    require(fsm.state() == DialogState::FollowUpWindow && !fsm.is_in_follow_up(),
            "follow-up routing must require an active thread");
}

void binds_root_dot_message_to_its_own_thread() {
    DialogFSM fsm;
    fsm.on_speech_posted("previous-thread", 1000);
    bridge::SpokenSegment segment;
    segment.message_ts = "1700000001.000100";
    segment.text = "Root Dot reply";
    require(fsm.on_dot_segment(segment) && fsm.state() == DialogState::Speaking,
            "root Dot message must start speaking");
    require(fsm.active_thread_ts() == segment.message_ts,
            "root Dot message must replace the active thread with its own timestamp");
    fsm.on_speaking_finished(2000);
    require(fsm.is_in_follow_up(), "root Dot message must establish follow-up routing");
    fsm.on_speech_posted("follow-up-post", 3000);
    require(fsm.active_thread_ts() == segment.message_ts,
            "follow-up must post into the root Dot message's thread");
    segment.thread_ts = "explicit-thread";
    require(fsm.on_dot_segment(segment) && fsm.active_thread_ts() == segment.thread_ts,
            "explicit thread timestamp must take precedence over the message timestamp");
}

void tracks_awaiting_dot_state_and_expires_on_timeout() {
    DialogFSM fsm;
    require(!fsm.is_awaiting_dot(), "idle must not await a Dot task");
    fsm.on_awaiting_dot_task(1000);
    require(fsm.is_awaiting_dot() && fsm.state() == DialogState::Listening,
            "bare Dot invocation must await a task while listening");
    fsm.on_tick(15999);
    require(fsm.is_awaiting_dot() && fsm.state() == DialogState::Listening,
            "awaiting Dot task must remain active until the 15 second deadline");
    fsm.on_tick(16000);
    require(!fsm.is_awaiting_dot() && fsm.state() == DialogState::Idle,
            "awaiting Dot task must expire to idle exactly at the deadline");

    fsm.on_awaiting_dot_task(1000);
    fsm.on_waiting_for_dot(2000);
    require(!fsm.is_awaiting_dot() && fsm.state() == DialogState::WaitingForDot,
            "Dot handoff must clear awaiting task state");
    fsm.on_awaiting_dot_task(3000);
    fsm.reset_to_idle();
    require(!fsm.is_awaiting_dot() && fsm.state() == DialogState::Idle,
            "reset must clear awaiting task state");
}

void preserves_root_thread_across_follow_up_turns_and_clears_on_error() {
    DialogFSM fsm;
    fsm.on_speech_posted("1700000001.000100", 1000);
    bridge::SpokenSegment segment;
    segment.text = "Reply 1";
    segment.thread_ts = "1700000001.000100";
    require(fsm.on_dot_segment(segment), "first reply must start speaking");
    fsm.on_speaking_finished(2000);
    require(fsm.is_in_follow_up() && fsm.active_thread_ts() == "1700000001.000100",
            "completed reply must open follow-up with the root thread");
    fsm.on_speech_posted("1700000002.000200", 3000);
    require(fsm.active_thread_ts() == "1700000001.000100",
            "follow-up post must preserve the root thread rather than use its reply timestamp");
    fsm.on_error();
    fsm.reset_to_idle();
    require(fsm.state() == DialogState::Idle && !fsm.is_in_follow_up() && fsm.active_thread_ts().empty(),
            "reset after error must clear follow-up and the root thread");
}

void busy_with_dot_and_waiting_timeout_fails_open_to_idle() {
    DialogFSM fsm;
    require(!fsm.is_busy_with_dot(), "idle must allow Alice turns");
    fsm.on_waiting_for_dot(1000);
    require(fsm.is_busy_with_dot() && fsm.state() == DialogState::WaitingForDot,
            "Dot handoff must become busy before Slack posting");
    fsm.on_speech_posted("waiting-thread");
    require(fsm.active_thread_ts() == "waiting-thread", "waiting must retain the posted thread");
    fsm.on_tick(60999);
    require(fsm.state() == DialogState::WaitingForDot && fsm.is_busy_with_dot(),
            "waiting must stay busy until the 60 second deadline");
    fsm.on_tick(61000);
    require(fsm.state() == DialogState::Idle && !fsm.is_busy_with_dot() && fsm.active_thread_ts().empty(),
            "waiting timeout must fail open to idle and clear the active thread");

    DialogFSM custom(100, 250);
    custom.on_waiting_for_dot(1000);
    custom.on_speech_posted("posted-thread", 1100);
    custom.on_tick(1250);
    require(custom.is_busy_with_dot(), "successful posting must refresh the custom waiting deadline");
    custom.on_tick(1349);
    require(custom.is_busy_with_dot(), "custom waiting deadline must not expire early");
    custom.on_tick(1350);
    require(custom.state() == DialogState::Idle && !custom.is_busy_with_dot() && custom.active_thread_ts().empty(),
            "custom waiting deadline must expire exactly");
    custom.on_speech_posted("legacy-thread");
    custom.on_tick(2000);
    require(custom.is_busy_with_dot(), "untimed posting must not inherit an expired waiting deadline");
    bridge::SpokenSegment segment;
    segment.text = "Reply";
    require(custom.on_dot_segment(segment) && custom.is_busy_with_dot(), "speaking must keep Alice suppressed");
    custom.on_tick(100000);
    require(custom.state() == DialogState::Speaking && custom.is_busy_with_dot(),
            "waiting deadlines must not interrupt Dot speech");
    custom.on_speaking_finished(100000);
    require(custom.state() == DialogState::FollowUpWindow && !custom.is_busy_with_dot(),
            "follow-up window must allow Alice turns");
}

void maps_states_to_expected_leds() {
    using hardware::LedState;
    const std::vector<std::pair<DialogState, LedState>> expected{
        {DialogState::Idle, LedState::Off},
        {DialogState::Listening, LedState::Listening},
        {DialogState::Transcribing, LedState::WaitingForDot},
        {DialogState::WaitingForDot, LedState::WaitingForDot},
        {DialogState::Speaking, LedState::Speaking},
        {DialogState::FollowUpWindow, LedState::Listening},
        {DialogState::Error, LedState::Error},
    };
    for (const auto& [state, led] : expected) {
        require(conversation::led_for_state(state) == led, "dialog state must map to expected LED");
    }
}

void handles_empty_segments_errors_and_follow_up_taps() {
    DialogFSM fsm(200);
    bridge::SpokenSegment segment;
    segment.thread_ts = "ignored";
    require(!fsm.on_dot_segment(segment) && fsm.state() == DialogState::Idle &&
            fsm.active_thread_ts().empty(), "empty segment must not change state or thread");
    fsm.on_speech_posted({});
    require(fsm.state() == DialogState::WaitingForDot && fsm.active_thread_ts().empty(),
            "empty post timestamp must not establish a thread");
    require(fsm.on_double_tap(0, false) == TapAction::None && fsm.state() == DialogState::WaitingForDot,
            "waiting must ignore taps");
    segment.text = "Reply";
    segment.thread_ts = "new-thread";
    require(fsm.on_dot_segment(segment) && fsm.active_thread_ts() == "new-thread",
            "reply must update the active thread");
    segment.thread_ts.clear();
    require(fsm.on_dot_segment(segment) && fsm.active_thread_ts() == "new-thread",
            "unthreaded reply must preserve the active thread");
    fsm.on_speaking_finished(100);
    require(fsm.on_double_tap(150, true) == TapAction::None && fsm.state() == DialogState::FollowUpWindow,
            "muted follow-up tap must not start listening");
    require(fsm.on_double_tap(200, false) == TapAction::StartListening && fsm.state() == DialogState::Listening,
            "unmuted follow-up tap must start listening");
    require(fsm.on_double_tap(201, false) == TapAction::None && fsm.state() == DialogState::Listening,
            "listening must ignore taps");
    fsm.on_tick(300);
    require(fsm.state() == DialogState::Listening, "old deadline must not interrupt listening");
    fsm.on_speech_posted("follow-up-post");
    require(fsm.active_thread_ts() == "new-thread", "follow-up post must preserve the active thread");
    fsm.on_error();
    require(fsm.state() == DialogState::Error && fsm.on_double_tap(400, false) == TapAction::None,
            "error state must ignore taps");
    fsm.reset_to_idle();
    require(fsm.state() == DialogState::Idle && fsm.active_thread_ts().empty(),
            "reset must clear state and thread");
    require(fsm.on_dot_segment(segment), "reply must start speaking after reset");
    require(fsm.on_double_tap(500, false) == TapAction::StopSpeaking && fsm.state() == DialogState::Idle,
            "unmuted tap must interrupt speech too");
    require(fsm.on_dot_segment(segment), "reply must restart speaking");
    fsm.on_speaking_finished(600);
    fsm.on_tick(799);
    require(fsm.state() == DialogState::FollowUpWindow, "custom window must not expire early");
    fsm.on_tick(800);
    require(fsm.state() == DialogState::Idle, "custom window must expire at deadline");
}

void preserves_fifo_order_and_wakes_on_close() {
    conversation::SpeechQueue queue;
    std::promise<void> consumed_two;
    auto consumed_two_future = consumed_two.get_future();
    std::promise<void> finished;
    auto finished_future = finished.get_future();
    std::vector<std::optional<bridge::SpokenSegment>> consumed;
    std::thread consumer([&] {
        consumed.push_back(queue.pop_wait());
        consumed.push_back(queue.pop_wait());
        consumed_two.set_value();
        consumed.push_back(queue.pop_wait());
        finished.set_value();
    });
    std::thread producer([&] {
        bridge::SpokenSegment first;
        first.text = "first";
        queue.push(first);
        bridge::SpokenSegment second;
        second.text = "second";
        queue.push(second);
    });
    producer.join();
    consumed_two_future.wait();
    const bool waited_for_close = finished_future.wait_for(std::chrono::milliseconds(20)) ==
                                  std::future_status::timeout;
    queue.close();
    consumer.join();
    require(consumed[0] && consumed[0]->text == "first", "first pushed segment must be popped first");
    require(consumed[1] && consumed[1]->text == "second", "second pushed segment must be popped second");
    require(waited_for_close, "empty open queue must block until close");
    require(!consumed[2], "close must wake consumer with nullopt when empty");
    require(queue.size() == 0, "consumed queue must be empty");
}

void caps_size_dropping_oldest() {
    conversation::SpeechQueue queue(2);
    for (const auto* text : {"a", "b", "c"}) {
        bridge::SpokenSegment segment;
        segment.text = text;
        queue.push(segment);
    }
    require(queue.size() == 2, "queue size must not exceed capacity");
    const auto first = queue.pop_wait();
    const auto second = queue.pop_wait();
    require(first && first->text == "b", "overflow must drop oldest segment");
    require(second && second->text == "c", "newest segment must follow in FIFO order");
    require(queue.size() == 0, "popping retained segments must empty queue");
}

} // namespace

int main() {
    const std::vector<std::pair<const char*, std::function<void()>>> tests{
        {"HandoffPhraseSelector.RotatesThroughAllThreeRussianPhrases", rotates_through_all_three_russian_phrases},
        {"DialogFSM.MuteBlocksStartListeningButAllowsInterruptingSpeech", mute_blocks_start_listening_but_allows_interrupting_speech},
        {"DialogFSM.TracksMultiMessageThreadAndExpiresFollowUpWindow", tracks_multi_message_thread_and_expires_follow_up_window},
        {"DialogFSM.BindsRootDotMessageToItsOwnThread", binds_root_dot_message_to_its_own_thread},
        {"DialogFSM.TracksAwaitingDotStateAndExpiresOnTimeout", tracks_awaiting_dot_state_and_expires_on_timeout},
        {"DialogFSM.PreservesRootThreadAcrossFollowUpTurnsAndClearsOnError", preserves_root_thread_across_follow_up_turns_and_clears_on_error},
        {"DialogFSM.BusyWithDotAndWaitingTimeoutFailsOpenToIdle", busy_with_dot_and_waiting_timeout_fails_open_to_idle},
        {"DialogFSM.MapsStatesToExpectedLeds", maps_states_to_expected_leds},
        {"DialogFSM.HandlesEmptySegmentsErrorsAndFollowUpTaps", handles_empty_segments_errors_and_follow_up_taps},
        {"SpeechQueue.PreservesFifoOrderAndWakesOnClose", preserves_fifo_order_and_wakes_on_close},
        {"SpeechQueue.CapsSizeDroppingOldest", caps_size_dropping_oldest},
    };
    int failures = 0;
    for (const auto& [name, run] : tests) {
        try {
            run();
            std::cout << "[PASS] " << name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "[FAIL] " << name << ": " << error.what() << '\n';
        }
    }
    return failures == 0 ? 0 : 1;
}

#include "bridge/mbedtls_transport.hpp"
#include "bridge/slack_client.hpp"
#include "conversation/dialog_fsm.hpp"
#include "conversation/handoff_phrases.hpp"
#include "conversation/speech_queue.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "hardware/ihardware.hpp"
#include "notification/queue.hpp"
#include "router/http_route_classifier.hpp"
#include "router/hashed_ml_classifier.hpp"
#include "router/uniproxy_proxy.hpp"
#include "voice/http_speech_client.hpp"

#ifdef __linux__
#include "hardware/plum_adapter.hpp"
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <deque>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

namespace {

std::atomic<bool> stop_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free);

void request_stop(int) {
    stop_requested.store(true);
}

std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct DotPostRequest {
    std::string text;
    dot_station::router::RouteSource source = dot_station::router::RouteSource::Classifier;
    bool needs_task_prompt = false;
    bool proactive_alert = false;
};

class PostQueue {
public:
    void push(DotPostRequest request) {
        {
            std::lock_guard lock(mutex_);
            if (closed_) return;
            if (requests_.size() == 32) requests_.pop_front();
            requests_.push_back(std::move(request));
        }
        ready_.notify_one();
    }

    std::optional<DotPostRequest> pop_wait_for(int timeout_ms) {
        std::unique_lock lock(mutex_);
        ready_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return closed_ || !requests_.empty(); });
        if (closed_ || requests_.empty()) return std::nullopt;
        auto request = std::move(requests_.front());
        requests_.pop_front();
        return request;
    }

    bool is_closed() const {
        std::lock_guard lock(mutex_);
        return closed_;
    }

    void close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
            requests_.clear();
        }
        ready_.notify_all();
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<DotPostRequest> requests_;
    bool closed_ = false;
};

std::string read_notification_chime() {
    for (const auto* path : {"assets/notification.wav", "/data/opt/station-dot/assets/notification.wav"}) {
        std::ifstream input(path, std::ios::binary);
        if (!input) continue;
        std::string bytes(std::istreambuf_iterator<char>{input}, {});
        if (!input.bad() && !bytes.empty()) return bytes;
    }
    return {};
}

#ifndef __linux__
class ConsoleHardware : public dot_station::hardware::IHardware {
public:
    explicit ConsoleHardware(dot_station::core::Logger& logger) : logger_(logger) {}

    bool set_led(dot_station::hardware::LedState state) override {
        if (state != led_) {
            logger_.info("hardware", "LED state=" + std::to_string(static_cast<int>(state)));
            led_ = state;
        }
        return true;
    }
    bool is_muted() const override { return false; }
    bool play_wav(std::string_view wav_bytes) override {
        logger_.info("hardware", "WAV playback bytes=" + std::to_string(wav_bytes.size()));
        return true;
    }
    void stop_playback() override {}

private:
    dot_station::core::Logger& logger_;
    dot_station::hardware::LedState led_ = dot_station::hardware::LedState::Off;
};
#endif

int run_proxy(const dot_station::core::Config& cfg, dot_station::core::Logger& logger) {
    using namespace dot_station;
    logger.set_level(cfg.log_level);
    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);
    std::unique_ptr<router::IRouteClassifier> classifier;
    if (!cfg.classifier_url.empty()) {
        classifier = std::make_unique<router::HttpRouteClassifier>(cfg.classifier_url, logger);
    } else {
        classifier = std::make_unique<router::HashedMlClassifier>();
    }
    router::IntentRouter intent_router(classifier.get());
    auto dialer = router::make_mbedtls_upstream_dialer(cfg.uniproxy_upstream_url, cfg.ca_bundle_path, logger);
    router::UniproxyProxy proxy(static_cast<std::uint16_t>(cfg.uniproxy_proxy_port), intent_router, logger,
                                std::move(dialer));
    if (!proxy.start()) return 1;
    proxy.run(stop_requested);
    return 0;
}

int run(const dot_station::core::Config& cfg, dot_station::core::Logger& logger) {
    using namespace dot_station;
    logger.set_level(cfg.log_level);
    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);
    bridge::MbedTlsTransport transport(cfg.ca_bundle_path, logger);
    bridge::SlackClient client(cfg, logger, transport);
    std::unique_ptr<voice::HttpSpeechClient> http_speech;
    if (!cfg.speech_server_url.empty()) {
        http_speech = std::make_unique<voice::HttpSpeechClient>(cfg.speech_server_url, logger);
    }
    conversation::DialogFSM fsm;
    std::mutex fsm_mutex;
    std::atomic<std::int64_t> last_alice_activity_ms{0};
    bool unread_led_active = false; // Protected by fsm_mutex once workers start.
    notification::Queue notifications(cfg.state_dir + "/notifications.json");
    std::mutex notif_mutex;
    const auto chime = read_notification_chime();
    // A full notification queue must fit without dropping the oldest speech segments.
    conversation::SpeechQueue speech_queue(64);
    PostQueue post_queue;
    std::thread speech_thread;
    std::thread post_thread;
    std::thread proxy_thread;
    std::unique_ptr<router::IRouteClassifier> classifier;
    if (!cfg.classifier_url.empty()) {
        classifier = std::make_unique<router::HttpRouteClassifier>(cfg.classifier_url, logger);
    } else {
        classifier = std::make_unique<router::HashedMlClassifier>();
    }
    router::IntentRouter intent_router(classifier.get());
    auto dialer = router::make_mbedtls_upstream_dialer(cfg.uniproxy_upstream_url, cfg.ca_bundle_path, logger);
#ifdef __linux__
    hardware::PlumAdapter hw(logger, cfg.double_tap_window_ms);
    std::thread input_thread;
#else
    ConsoleHardware hw(logger);
#endif
    // Call under fsm_mutex while workers are running. Amber always yields to Alice and Dot.
    const auto set_led = [&](hardware::LedState state) {
        if (state == hardware::LedState::Unread &&
            (fsm.state() != conversation::DialogState::Idle ||
             now_ms() - last_alice_activity_ms.load() < 6000)) {
            state = hardware::LedState::Off;
        }
        hw.set_led(state);
        unread_led_active = state == hardware::LedState::Unread;
    };
    router::UniproxyProxy proxy(static_cast<std::uint16_t>(cfg.uniproxy_proxy_port), intent_router, logger,
                                std::move(dialer), [&](const router::RouteDecision& decision) {
        if (decision.read_notifications) {
            auto items = [&] {
                std::lock_guard lock(notif_mutex);
                return notifications.drain_all();
            }();
            // Queue the complete batch before the worker can finish its first item.
            std::lock_guard lock(fsm_mutex);
            for (const auto& item : items) {
                speech_queue.push(bridge::SpokenSegment{item.channel, item.ts,
                    item.thread_ts.empty() ? item.ts : item.thread_ts, item.text, false, false});
            }
        } else if (decision.clear_notifications) {
            {
                std::lock_guard lock(notif_mutex);
                notifications.clear();
            }
            {
                std::lock_guard lock(fsm_mutex);
                if (fsm.state() == conversation::DialogState::Idle) set_led(hardware::LedState::Off);
            }
            logger.info("notify", "Cleared unread notifications");
        } else if (decision.target == router::RouteTarget::Dot && decision.needs_task_prompt) {
            post_queue.push(DotPostRequest{"", decision.source, true});
        } else if (decision.target == router::RouteTarget::Dot && !decision.forwarded_text.empty()) {
            post_queue.push(DotPostRequest{decision.forwarded_text, decision.source, false});
        } else if (decision.silent_close) {
            std::lock_guard lock(fsm_mutex);
            fsm.reset_to_idle();
            std::lock_guard notif_lock(notif_mutex);
            set_led(notifications.empty() ? hardware::LedState::Off : hardware::LedState::Unread);
        }
    }, /*suppress_dot_responses=*/true, [&] {
        std::lock_guard lock(fsm_mutex);
        const auto before = fsm.state();
        fsm.on_tick(now_ms());
        if (before == conversation::DialogState::WaitingForDot &&
            fsm.state() == conversation::DialogState::Idle) {
            set_led(hardware::LedState::Off);
        }
        return fsm.is_busy_with_dot();
    }, [&] {
        std::lock_guard lock(fsm_mutex);
        fsm.on_tick(now_ms());
        return fsm.is_in_follow_up();
    }, [&] {
        std::lock_guard lock(fsm_mutex);
        fsm.on_tick(now_ms());
        return fsm.is_awaiting_dot();
    }, [&] {
        std::lock_guard lock(notif_mutex);
        return !notifications.empty();
    }, [&] {
        last_alice_activity_ms.store(now_ms());
        std::lock_guard lock(fsm_mutex);
        if (fsm.state() == conversation::DialogState::Idle && unread_led_active) {
            set_led(hardware::LedState::Off);
        }
    });
    set_led(hardware::LedState::Off);
    int exit_code = 0;
    try {
        notifications.load();
        const auto auth = client.auth_test();
        if (auth.ok) {
            logger.info("slack", "Authenticated bot_id=" + auth.bot_id + " user_id=" + auth.user_id);
            const std::string cursor(notifications.last_seen_ts());
            if (!cursor.empty()) {
                const auto history = client.fetch_history(cursor);
                if (history.ok) {
                    bridge::ResponseAssembler assembler(cfg.channel_id, cfg.dot_bot_id);
                    for (const auto& message : history.messages) {
                        if (const auto segment = assembler.on_event(message)) {
                            notifications.enqueue(notification::NotificationItem{"", segment->channel,
                                segment->message_ts, segment->thread_ts, segment->text, now_ms()});
                        }
                    }
                }
            }
        } else {
            logger.warn("slack", "auth.test failed: " + auth.error);
        }
        if (!notifications.empty()) {
            set_led(hardware::LedState::Unread);
            logger.info("notify", "Unread notifications pending count=" + std::to_string(notifications.size()));
        }
        speech_thread = std::thread([&] {
            while (const auto segment = speech_queue.pop_wait()) {
                {
                    std::lock_guard lock(fsm_mutex);
                    fsm.on_tick(now_ms());
                    if (stop_requested.load() || !fsm.on_dot_segment(*segment)) continue;
                    set_led(hardware::LedState::Speaking);
                }
                auto tts = proxy.synthesize_tts(segment->text, cfg.tts_voice);
                if (!tts.ok && cfg.tts_voice != "shitova.gpu" && tts.error.find("System.") != std::string::npos) {
                    logger.warn("speech", "Voice '" + cfg.tts_voice + "' rejected; retrying with shitova.gpu");
                    tts = proxy.synthesize_tts(segment->text, "shitova.gpu");
                }
                if (!tts.ok && http_speech) {
                    logger.info("speech", "Uniproxy TTS failed; falling back to HTTP: " + tts.error);
                    tts = http_speech->synthesize(segment->text);
                }
                bool should_play = false;
                {
                    std::lock_guard lock(fsm_mutex);
                    should_play = tts.ok && !stop_requested.load() &&
                                  fsm.state() == conversation::DialogState::Speaking;
                    if (!tts.ok) {
                        logger.warn("speech", "TTS failed: " + tts.error);
                        fsm.on_error();
                        set_led(hardware::LedState::Error);
                    }
                }
                const bool played = should_play && hw.play_wav(tts.wav_bytes);
                bool should_trigger_listening = false;
                {
                    std::lock_guard lock(fsm_mutex);
                    if (played && segment->is_interim) {
                        fsm.on_waiting_for_dot(now_ms());
                        set_led(hardware::LedState::WaitingForDot);
                        logger.info("tandem", "Interim Dot status spoken; staying in WaitingForDot");
                    } else {
                        if (played) fsm.on_speaking_finished(now_ms());
                        else fsm.reset_to_idle();
                        should_trigger_listening = played && !stop_requested.load() && !hw.is_muted() &&
                                                   speech_queue.size() == 0 && fsm.is_in_follow_up();
                        std::lock_guard notif_lock(notif_mutex);
                        set_led(!should_trigger_listening && !notifications.empty()
                                       ? hardware::LedState::Unread : hardware::LedState::Off);
                    }
                }
                if (should_trigger_listening) {
                    if (hw.trigger_listening()) {
                        logger.info("tandem", "Triggered wake-wordless follow-up listening");
                    } else {
                        logger.warn("tandem", "Failed to trigger follow-up listening");
                    }
                }
            }
        });
        post_thread = std::thread([&] {
            conversation::HandoffPhraseSelector handoff_phrases;
            std::unordered_map<std::string, std::string> handoff_wav_cache;
            const auto posting_failed = [&] {
                {
                    std::lock_guard lock(fsm_mutex);
                    fsm.on_error();
                    set_led(hardware::LedState::Error);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                std::lock_guard lock(fsm_mutex);
                if (fsm.state() == conversation::DialogState::Error) {
                    fsm.reset_to_idle();
                    set_led(hardware::LedState::Off);
                }
            };
            while (true) {
                const auto request = post_queue.pop_wait_for(500);
                if (stop_requested.load()) break;
                if (!request) {
                    if (post_queue.is_closed()) break;
                    std::lock_guard lock(fsm_mutex);
                    std::lock_guard notif_lock(notif_mutex);
                    if (fsm.state() == conversation::DialogState::Idle && !notifications.empty() &&
                        !unread_led_active && now_ms() - last_alice_activity_ms.load() >= 6000) {
                        set_led(hardware::LedState::Unread);
                    }
                    continue;
                }
                try {
                    if (request->proactive_alert) {
                        if (!stop_requested.load() && !hw.is_muted()) {
                            if (!chime.empty()) hw.play_wav(chime);
                            bool should_trigger_listening = false;
                            {
                                std::lock_guard lock(fsm_mutex);
                                std::lock_guard notif_lock(notif_mutex);
                                should_trigger_listening = fsm.state() == conversation::DialogState::Idle &&
                                                           !notifications.empty();
                                if (should_trigger_listening) set_led(hardware::LedState::Off);
                            }
                            if (should_trigger_listening) {
                                hw.trigger_listening();
                                logger.info("notify", "Triggered wake-wordless listening for proactive notification");
                                for (int step = 0; step < 50; ++step) {
                                    if (stop_requested.load()) break;
                                    {
                                        std::lock_guard lock(fsm_mutex);
                                        std::lock_guard notif_lock(notif_mutex);
                                        if (fsm.state() != conversation::DialogState::Idle || notifications.empty()) break;
                                    }
                                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                                }
                            }
                        }
                        // Muted alerts and unanswered listening windows both leave a silent amber indicator.
                        if (!stop_requested.load()) {
                            std::lock_guard lock(fsm_mutex);
                            std::lock_guard notif_lock(notif_mutex);
                            if (fsm.state() == conversation::DialogState::Idle && !notifications.empty()) {
                                set_led(hardware::LedState::Unread);
                            }
                        }
                        continue;
                    }
                    if (request->needs_task_prompt) {
                        const std::string phrase = "Что передать Доту?";
                        auto cached = handoff_wav_cache.find(phrase);
                        if (cached == handoff_wav_cache.end()) {
                            auto tts = proxy.synthesize_tts(phrase, "shitova.gpu", 8000);
                            if (tts.ok) {
                                cached = handoff_wav_cache.emplace(phrase, std::move(tts.wav_bytes)).first;
                            }
                        }
                        std::string_view prompt_wav = chime;
                        if (cached != handoff_wav_cache.end() && !cached->second.empty()) {
                            prompt_wav = cached->second;
                        }
                        if (!prompt_wav.empty() && !hw.play_wav(prompt_wav)) {
                            logger.warn("tandem", "bare Dot task prompt playback failed");
                        }
                        {
                            std::lock_guard lock(fsm_mutex);
                            set_led(hardware::LedState::Off);
                            fsm.on_awaiting_dot_task(now_ms());
                        }
                        if (!stop_requested.load() && !hw.is_muted()) {
                            if (hw.trigger_listening()) {
                                logger.info("tandem", "Prompted for bare Dot task and triggered listening");
                            } else {
                                logger.warn("tandem", "Failed to trigger bare Dot task listening");
                            }
                        }
                        continue;
                    }
                    {
                        std::lock_guard lock(fsm_mutex);
                        fsm.on_tick(now_ms());
                        fsm.on_waiting_for_dot(now_ms());
                        set_led(hardware::LedState::WaitingForDot);
                    }
                    // Explicit Dot requests and follow-up continuations use only the soft chime.
                    std::string_view feedback_wav = chime;
                    if (request->source == router::RouteSource::Classifier) {
                        const std::string phrase(handoff_phrases.next());
                        auto cached = handoff_wav_cache.find(phrase);
                        if (cached == handoff_wav_cache.end()) {
                            auto tts = proxy.synthesize_tts(phrase, "shitova.gpu", 8000);
                            if (tts.ok) {
                                cached = handoff_wav_cache.emplace(phrase, std::move(tts.wav_bytes)).first;
                            }
                        }
                        if (cached != handoff_wav_cache.end() && !cached->second.empty()) {
                            feedback_wav = cached->second;
                        }
                    }
                    if (!feedback_wav.empty() && !hw.play_wav(feedback_wav)) {
                        logger.warn("tandem", "handoff audio playback failed");
                    }
                    std::string active_thread_ts;
                    {
                        std::lock_guard lock(fsm_mutex);
                        active_thread_ts = fsm.active_thread_ts();
                    }
                    if (stop_requested.load()) break;
                    const auto posted = client.post_message(request->text, active_thread_ts);
                    if (posted.ok) {
                        logger.info("tandem", "Posted to Slack ts=" + posted.ts);
                        std::lock_guard lock(fsm_mutex);
                        fsm.on_speech_posted(posted.ts, now_ms());
                        set_led(hardware::LedState::WaitingForDot);
                    } else {
                        logger.warn("tandem", "Slack post failed: " + posted.error);
                        posting_failed();
                    }
                } catch (const std::exception& error) {
                    logger.warn("tandem", "Slack handoff failed: " + std::string(error.what()));
                    posting_failed();
                } catch (...) {
                    logger.warn("tandem", "Slack handoff failed");
                    posting_failed();
                }
            }
        });
#ifdef __linux__
        input_thread = std::thread([&] {
            hw.poll_input_events([&] {
                std::lock_guard lock(fsm_mutex);
                const auto action = fsm.on_double_tap(now_ms(), hw.is_muted());
                if (action == conversation::TapAction::StopSpeaking) {
                    speech_queue.clear();
                    hw.stop_playback();
                }
                if (action != conversation::TapAction::None) {
                    set_led(conversation::led_for_state(fsm.state()));
                }
            }, [&] {
                std::lock_guard lock(fsm_mutex);
                const auto before = fsm.state();
                fsm.on_tick(now_ms());
                if (before == conversation::DialogState::WaitingForDot &&
                    fsm.state() == conversation::DialogState::Idle) {
                    set_led(hardware::LedState::Off);
                }
                return stop_requested.load();
            });
            // Interrupt aplay even if the playback worker is still waiting for it.
            if (stop_requested.load()) hw.stop_playback();
        });
#endif
        if (proxy.start()) {
            proxy_thread = std::thread([&] {
                try {
                    proxy.run(stop_requested);
                } catch (const std::exception& error) {
                    logger.warn("tandem", "proxy stopped: " + std::string(error.what()));
                } catch (...) {
                    logger.warn("tandem", "proxy stopped");
                }
            });
        } else {
            logger.warn("tandem", "proxy unavailable; continuing Slack-only runtime");
        }
        client.run_socket_loop([&](const bridge::SpokenSegment& segment) {
            bool is_dialog_reply = false;
            {
                std::lock_guard lock(fsm_mutex);
                fsm.on_tick(now_ms());
                const auto st = fsm.state();
                const auto active_thread = fsm.active_thread_ts();
                is_dialog_reply =
                    st == conversation::DialogState::WaitingForDot ||
                    st == conversation::DialogState::Speaking ||
                    (st == conversation::DialogState::FollowUpWindow && !active_thread.empty() &&
                     (segment.thread_ts == active_thread || segment.message_ts == active_thread));
            }
            if (is_dialog_reply) {
                {
                    std::lock_guard lock(notif_mutex);
                    notifications.advance_last_seen_ts(segment.message_ts);
                }
                logger.info("slack", "Queued segment thread=" + segment.thread_ts +
                            " delta=" + (segment.is_delta ? "1" : "0") +
                            " bytes=" + std::to_string(segment.text.size()));
                speech_queue.push(segment);
            } else {
                bool enqueued = false;
                std::size_t unread = 0;
                {
                    std::lock_guard lock(notif_mutex);
                    enqueued = notifications.enqueue(notification::NotificationItem{"", segment.channel,
                        segment.message_ts, segment.thread_ts, segment.text, now_ms()});
                    unread = notifications.size();
                }
                if (enqueued) {
                    logger.info("notify", "Queued proactive notification ts=" + segment.message_ts +
                                " unread=" + std::to_string(unread));
                    post_queue.push(DotPostRequest{"", router::RouteSource::Classifier, false, /*proactive_alert=*/true});
                }
            }
        }, stop_requested);
    } catch (const std::exception& error) {
        logger.error("runtime", error.what());
        exit_code = 1;
    }
    stop_requested.store(true);
    proxy.stop();
    post_queue.close();
    speech_queue.close();
    hw.stop_playback();
    if (proxy_thread.joinable()) proxy_thread.join();
    if (post_thread.joinable()) post_thread.join();
    if (speech_thread.joinable()) speech_thread.join();
#ifdef __linux__
    if (input_thread.joinable()) input_thread.join();
#endif
    set_led(hardware::LedState::Off);
    return exit_code;
}

} // namespace

int main(int argc, char* argv[]) {
    using namespace dot_station::core;

    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::cout << "station-dot 0.1.0\n";
        return 0;
    }
    if (argc == 3 && (std::string_view(argv[1]) == "--check-config" ||
                      std::string_view(argv[1]) == "--listen-slack" ||
                      std::string_view(argv[1]) == "--uniproxy-proxy" ||
                      std::string_view(argv[1]) == "--run")) {
        const auto result = load_config_file(argv[2], [](std::string_view name) -> std::optional<std::string> {
            const std::string key(name);
            if (const char* value = std::getenv(key.c_str())) {
                return std::string(value);
            }
            return std::nullopt;
        });
        Logger logger(std::cerr);
        if (!result.ok()) {
            logger.error("config", result.error);
            return 1;
        }
        const auto& cfg = *result.config;
        if (std::string_view(argv[1]) == "--uniproxy-proxy") return run_proxy(cfg, logger);
        if (std::string_view(argv[1]) == "--run") return run(cfg, logger);
        if (std::string_view(argv[1]) == "--listen-slack") {
            logger.set_level(cfg.log_level);
            std::signal(SIGINT, request_stop);
            std::signal(SIGTERM, request_stop);
            dot_station::bridge::MbedTlsTransport transport(cfg.ca_bundle_path, logger);
            dot_station::bridge::SlackClient client(cfg, logger, transport);
            const auto auth = client.auth_test();
            if (auth.ok) {
                logger.info("slack", "Authenticated bot_id=" + auth.bot_id + " user_id=" + auth.user_id);
            } else {
                logger.warn("slack", "auth.test failed: " + auth.error);
            }
            client.run_socket_loop([](const dot_station::bridge::SpokenSegment& segment) {
                std::cout << "[SPEAK] thread=" << segment.thread_ts << " delta=" << (segment.is_delta ? 1 : 0)
                          << " text=" << segment.text << '\n' << std::flush;
            }, stop_requested);
            return 0;
        }
        std::ostringstream message;
        message << "channel_id=" << cfg.channel_id << " dot_bot_id=" << cfg.dot_bot_id
                << " speech_server_url=" << cfg.speech_server_url
                << " app_token=" << cfg.slack_app_token << " bot_token=" << cfg.slack_bot_token;
        logger.info("config", message.str());
        return 0;
    }
    std::cerr << "Usage: station-dot --version | --check-config <path> | --listen-slack <path> | --run <path>"
                 " | --uniproxy-proxy <path>\n";
    return 2;
}

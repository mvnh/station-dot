#include "bridge/mbedtls_transport.hpp"
#include "bridge/slack_client.hpp"
#include "conversation/dialog_fsm.hpp"
#include "conversation/speech_queue.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "hardware/ihardware.hpp"
#include "router/http_route_classifier.hpp"
#include "router/uniproxy_proxy.hpp"
#include "voice/http_speech_client.hpp"

#ifdef __linux__
#include "hardware/plum_adapter.hpp"
#endif

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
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
    std::unique_ptr<router::HttpRouteClassifier> classifier;
    if (!cfg.classifier_url.empty()) {
        classifier = std::make_unique<router::HttpRouteClassifier>(cfg.classifier_url, logger);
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
    voice::HttpSpeechClient speech(cfg.speech_server_url, logger);
    conversation::DialogFSM fsm;
    std::mutex fsm_mutex;
    conversation::SpeechQueue speech_queue;
    std::thread speech_thread;
#ifdef __linux__
    hardware::PlumAdapter hw(logger, cfg.double_tap_window_ms);
    std::thread input_thread;
#else
    ConsoleHardware hw(logger);
#endif
    hw.set_led(hardware::LedState::Off);
    int exit_code = 0;
    try {
        speech_thread = std::thread([&] {
            while (const auto segment = speech_queue.pop_wait()) {
                {
                    std::lock_guard lock(fsm_mutex);
                    fsm.on_tick(now_ms());
                    if (stop_requested.load() || !fsm.on_dot_segment(*segment)) continue;
                    hw.set_led(hardware::LedState::Speaking);
                }
                const auto tts = speech.synthesize(segment->text);
                bool should_play = false;
                {
                    std::lock_guard lock(fsm_mutex);
                    should_play = tts.ok && !stop_requested.load() &&
                                  fsm.state() == conversation::DialogState::Speaking;
                    if (!tts.ok) {
                        logger.warn("speech", "TTS failed: " + tts.error);
                        fsm.on_error();
                        hw.set_led(hardware::LedState::Error);
                    }
                }
                const bool played = should_play && hw.play_wav(tts.wav_bytes);
                {
                    std::lock_guard lock(fsm_mutex);
                    if (played) fsm.on_speaking_finished(now_ms());
                    else fsm.reset_to_idle();
                    hw.set_led(hardware::LedState::Off);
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
                    hw.set_led(conversation::led_for_state(fsm.state()));
                }
            }, [&] {
                std::lock_guard lock(fsm_mutex);
                fsm.on_tick(now_ms());
                return stop_requested.load();
            });
            // Interrupt aplay even if the playback worker is still waiting for it.
            if (stop_requested.load()) hw.stop_playback();
        });
#endif
        const auto auth = client.auth_test();
        if (auth.ok) {
            logger.info("slack", "Authenticated bot_id=" + auth.bot_id + " user_id=" + auth.user_id);
        } else {
            logger.warn("slack", "auth.test failed: " + auth.error);
        }
        client.run_socket_loop([&](const bridge::SpokenSegment& segment) {
            logger.info("slack", "Queued segment thread=" + segment.thread_ts +
                        " delta=" + (segment.is_delta ? "1" : "0") +
                        " bytes=" + std::to_string(segment.text.size()));
            speech_queue.push(segment);
        }, stop_requested);
    } catch (const std::exception& error) {
        logger.error("runtime", error.what());
        exit_code = 1;
    }
    stop_requested.store(true);
    speech_queue.close();
    hw.stop_playback();
    if (speech_thread.joinable()) speech_thread.join();
#ifdef __linux__
    if (input_thread.joinable()) input_thread.join();
#endif
    hw.set_led(hardware::LedState::Off);
    return exit_code;
}

} // namespace

int main(int argc, char* argv[]) {
    using namespace dot_station::core;

    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::cout << "dot-station 0.1.0\n";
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
    std::cerr << "Usage: dot-station --version | --check-config <path> | --listen-slack <path> | --run <path>"
                 " | --uniproxy-proxy <path>\n";
    return 2;
}

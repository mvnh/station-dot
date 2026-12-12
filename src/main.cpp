#include "bridge/mbedtls_transport.hpp"
#include "bridge/slack_client.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace {

std::atomic<bool> stop_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free);

void request_stop(int) {
    stop_requested.store(true);
}

} // namespace

int main(int argc, char* argv[]) {
    using namespace dot_station::core;

    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::cout << "dot-station 0.1.0\n";
        return 0;
    }
    if (argc == 3 && (std::string_view(argv[1]) == "--check-config" ||
                      std::string_view(argv[1]) == "--listen-slack")) {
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
    std::cerr << "Usage: dot-station --version | --check-config <path> | --listen-slack <path>\n";
    return 2;
}

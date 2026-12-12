#include "core/config.hpp"
#include "core/logger.hpp"

#include <cstdlib>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

int main(int argc, char* argv[]) {
    using namespace dot_station::core;

    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::cout << "dot-station 0.1.0\n";
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--check-config") {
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
        std::ostringstream message;
        message << "channel_id=" << cfg.channel_id << " dot_bot_id=" << cfg.dot_bot_id
                << " speech_server_url=" << cfg.speech_server_url
                << " app_token=" << cfg.slack_app_token << " bot_token=" << cfg.slack_bot_token;
        logger.info("config", message.str());
        return 0;
    }
    std::cerr << "Usage: dot-station --version | --check-config <path>\n";
    return 2;
}

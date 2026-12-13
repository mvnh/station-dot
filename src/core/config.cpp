#include "core/config.hpp"

#include <charconv>
#include <fstream>
#include <iterator>
#include <set>
#include <utility>

namespace dot_station::core {
namespace {

std::string_view trim(std::string_view text) {
    const auto begin = text.find_first_not_of(" \t\r");
    if (begin == std::string_view::npos) {
        return {};
    }
    return text.substr(begin, text.find_last_not_of(" \t\r") - begin + 1);
}

std::string_view without_comment(std::string_view line) {
    bool quoted = false;
    bool escaped = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (escaped) {
            escaped = false;
        } else if (quoted && c == '\\') {
            escaped = true;
        } else if (c == '"') {
            quoted = !quoted;
        } else if (!quoted && c == '#') {
            return line.substr(0, i);
        }
    }
    return line;
}

std::optional<std::string> parse_string(std::string_view text) {
    if (text.size() < 2 || text.front() != '"' || text.back() != '"') {
        return std::nullopt;
    }
    std::string result;
    for (std::size_t i = 1; i + 1 < text.size(); ++i) {
        char c = text[i];
        if (c == '"' || static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
            return std::nullopt;
        }
        if (c == '\\') {
            if (++i >= text.size() - 1) {
                return std::nullopt;
            }
            switch (text[i]) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case 'b': c = '\b'; break;
            case 't': c = '\t'; break;
            case 'n': c = '\n'; break;
            case 'f': c = '\f'; break;
            case 'r': c = '\r'; break;
            default: return std::nullopt;
            }
        }
        result.push_back(c);
    }
    return result;
}

ConfigResult failure(std::string error) {
    return {std::nullopt, std::move(error)};
}

} // namespace

ConfigResult parse_config_toml(std::string_view toml_text, const EnvLookup& env_lookup) {
    Config cfg;
    std::string section;
    std::set<std::string> sections;
    std::set<std::string> keys;
    std::size_t line_number = 0;
    while (!toml_text.empty()) {
        ++line_number;
        const auto newline = toml_text.find('\n');
        const auto line = trim(without_comment(toml_text.substr(0, newline)));
        toml_text = newline == std::string_view::npos ? std::string_view{} : toml_text.substr(newline + 1);
        const auto syntax_error = [line_number]() {
            // Never echo input: even malformed keys/sections can contain secrets.
            return failure("Invalid configuration at line " + std::to_string(line_number));
        };
        if (line.empty()) {
            continue;
        }
        if (line.front() == '[') {
            if (line.back() != ']') {
                return syntax_error();
            }
            section = trim(line.substr(1, line.size() - 2));
            if ((section != "slack" && section != "speech" && section != "hardware" && section != "runtime" &&
                 section != "router") ||
                !sections.insert(section).second) {
                return syntax_error();
            }
            continue;
        }
        const auto equals = line.find('=');
        if (equals == std::string_view::npos || section.empty()) {
            return syntax_error();
        }
        const auto key = trim(line.substr(0, equals));
        const auto raw_value = trim(line.substr(equals + 1));
        if (!keys.insert(section + "." + std::string(key)).second) {
            return syntax_error();
        }
        if ((section == "hardware" && key == "double_tap_window_ms") ||
            (section == "router" && key == "uniproxy_proxy_port")) {
            auto number = raw_value;
            if (number.empty()) {
                return syntax_error();
            }
            if (number.starts_with('+')) {
                number.remove_prefix(1);
                if (number.empty() || number.front() == '-') {
                    return syntax_error();
                }
            }
            auto& destination = section == "hardware" ? cfg.double_tap_window_ms : cfg.uniproxy_proxy_port;
            const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), destination);
            if (error != std::errc{} || end != number.data() + number.size() ||
                (number.size() > 1 && number.front() == '0') ||
                (number.size() > 2 && number.starts_with("-0"))) {
                return syntax_error();
            }
            continue;
        }
        const auto value = parse_string(raw_value);
        if (!value) {
            return syntax_error();
        }
        if (section == "slack" && key == "channel_id") {
            cfg.channel_id = *value;
        } else if (section == "slack" && key == "dot_bot_id") {
            cfg.dot_bot_id = *value;
        } else if (section == "slack" && key == "app_token") {
            cfg.slack_app_token = Secret(*value);
        } else if (section == "slack" && key == "bot_token") {
            cfg.slack_bot_token = Secret(*value);
        } else if (section == "speech" && key == "server_url") {
            cfg.speech_server_url = *value;
        } else if (section == "speech" && key == "tts_voice") {
            cfg.tts_voice = *value;
        } else if (section == "runtime" && key == "state_dir") {
            cfg.state_dir = *value;
        } else if (section == "runtime" && key == "ca_bundle_path") {
            cfg.ca_bundle_path = *value;
        } else if (section == "router" && key == "uniproxy_upstream_url") {
            cfg.uniproxy_upstream_url = *value;
        } else if (section == "router" && key == "classifier_url") {
            cfg.classifier_url = *value;
        } else if (section == "runtime" && key == "log_level") {
            if (*value == "debug") cfg.log_level = LogLevel::Debug;
            else if (*value == "info") cfg.log_level = LogLevel::Info;
            else if (*value == "warn") cfg.log_level = LogLevel::Warn;
            else if (*value == "error") cfg.log_level = LogLevel::Error;
            else return failure("runtime.log_level must be debug, info, warn, or error");
        } else {
            return syntax_error();
        }
    }

    if (env_lookup) {
        if (auto value = env_lookup("SLACK_APP_TOKEN"); value && !value->empty()) {
            cfg.slack_app_token = Secret(std::move(*value));
        }
        if (auto value = env_lookup("SLACK_BOT_TOKEN"); value && !value->empty()) {
            cfg.slack_bot_token = Secret(std::move(*value));
        }
        if (auto value = env_lookup("SPEECH_SERVER_URL"); value && !value->empty()) {
            cfg.speech_server_url = std::move(*value);
        }
        if (auto value = env_lookup("SSL_CERT_FILE"); value && !value->empty()) {
            cfg.ca_bundle_path = std::move(*value);
        }
    }
    if (cfg.ca_bundle_path.empty()) {
#ifdef __APPLE__
        cfg.ca_bundle_path = "/etc/ssl/cert.pem";
#else
        cfg.ca_bundle_path = "/system/vendor/quasar/ca-certificates.crt";
#endif
    }
    if (cfg.channel_id.empty()) {
        return failure("slack.channel_id must not be empty");
    }
    if (cfg.dot_bot_id.empty()) {
        return failure("slack.dot_bot_id must not be empty");
    }
    if (!cfg.slack_app_token.value().starts_with("xapp-")) {
        return failure("slack.app_token must start with xapp-");
    }
    if (!cfg.slack_bot_token.value().starts_with("xoxb-") && !cfg.slack_bot_token.value().starts_with("xoxp-")) {
        return failure("slack.bot_token must start with xoxb- or xoxp-");
    }
    if (!cfg.speech_server_url.empty() && !cfg.speech_server_url.starts_with("http://") &&
        !cfg.speech_server_url.starts_with("https://")) {
        return failure("speech.server_url must start with http:// or https://");
    }
    if (cfg.tts_voice.empty() || cfg.tts_voice.size() > 40 ||
        cfg.tts_voice.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") !=
            std::string::npos) {
        return failure("speech.tts_voice must be 1..40 characters from A-Z, a-z, 0-9, dot, underscore, or hyphen");
    }
    if (cfg.double_tap_window_ms < 150 || cfg.double_tap_window_ms > 1000) {
        return failure("hardware.double_tap_window_ms must be between 150 and 1000");
    }
    if (cfg.uniproxy_proxy_port < 1024 || cfg.uniproxy_proxy_port > 65535) {
        return failure("router.uniproxy_proxy_port must be between 1024 and 65535");
    }
    if (!cfg.uniproxy_upstream_url.starts_with("wss://")) {
        return failure("router.uniproxy_upstream_url must start with wss://");
    }
    if (!cfg.classifier_url.empty() && !cfg.classifier_url.starts_with("http://")) {
        return failure("router.classifier_url must start with http://");
    }
    return {std::move(cfg), {}};
}

ConfigResult load_config_file(const std::string& path, const EnvLookup& env_lookup) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return failure("Unable to open configuration file");
    }
    const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    if (file.bad()) {
        return failure("Unable to read configuration file");
    }
    return parse_config_toml(text, env_lookup);
}

} // namespace dot_station::core

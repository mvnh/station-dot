#pragma once

#include "core/logger.hpp"
#include "core/secret.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace dot_station::core {

struct Config {
    std::string channel_id;
    std::string dot_bot_id;
    Secret slack_app_token;
    Secret slack_bot_token;
    std::string speech_server_url;
    std::string tts_voice = "ermil.gpu";
    std::string state_dir = "/data/opt/dot-station/state";
    std::string ca_bundle_path;
    int double_tap_window_ms = 400;
    int uniproxy_proxy_port = 18080;
    std::string uniproxy_upstream_url = "wss://uniproxy.alice.yandex.net/uni.ws";
    std::string classifier_url;
    LogLevel log_level = LogLevel::Info;
};

struct ConfigResult {
    std::optional<Config> config;
    std::string error;
    bool ok() const noexcept { return config.has_value(); }
};

using EnvLookup = std::function<std::optional<std::string>(std::string_view)>;

ConfigResult parse_config_toml(std::string_view toml_text, const EnvLookup& env_lookup = {});
ConfigResult load_config_file(const std::string& path, const EnvLookup& env_lookup = {});

} // namespace dot_station::core

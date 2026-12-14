#include "core/config.hpp"
#include "core/logger.hpp"
#include "core/secret.hpp"

#include <iostream>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

using namespace dot_station::core;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::string valid_toml() {
    return R"toml(
# Full configuration, with whitespace and inline comments.
 [slack]
 channel_id = "C0000000000" # comment outside quotes
 dot_bot_id = "B0000000000"
 app_token = "xapp-REPLACE_ME"
 bot_token = "xoxb-REPLACE_ME"
 [speech]
 server_url = "http://192.168.1.10:8088"
 [hardware]
 double_tap_window_ms = 450
 [runtime]
 state_dir = "/tmp/dot#state"
 log_level = "debug"
)toml";
}

std::string replacing(std::string text, std::string_view from, std::string_view to) {
    const auto position = text.find(from);
    require(position != std::string::npos, "test fixture replacement missing");
    text.replace(position, from.size(), to);
    return text;
}

void secret_masks_on_stream_and_masked() {
    const Secret secret("xapp-super-secret-123");
    std::ostringstream out;
    out << secret;
    require(out.str() == "[REDACTED]", "stream must redact secret");
    require(secret.masked() == "[REDACTED]", "masked must redact secret");
    require(out.str().find("super-secret") == std::string::npos, "stream leaked secret");
    require(secret.masked().find("super-secret") == std::string_view::npos, "masked leaked secret");
    const Secret empty;
    std::ostringstream empty_out;
    empty_out << empty;
    require(empty.empty() && empty.masked().empty() && empty_out.str().empty(), "empty secret must output nothing");
}

void secret_copy_and_move() {
    for (const std::string value : {std::string("short"), std::string(128, 'x')}) {
        Secret original(value);
        Secret copied(original);
        require(copied.value() == value && original.value() == value, "copy must preserve both values");
        Secret moved(std::move(original));
        require(moved.value() == value && original.empty(), "move must empty source");
        original = copied;
        require(original.value() == value, "copy assignment must preserve value");
        copied = std::move(moved);
        require(copied.value() == value && moved.empty(), "move assignment must empty source");
    }
}

void config_parses_valid_toml_and_applies_env_overrides() {
    const auto parsed = parse_config_toml(valid_toml());
    require(parsed.ok() && parsed.error.empty(), "full TOML must parse");
    const auto& cfg = *parsed.config;
    require(cfg.channel_id == "C0000000000" && cfg.dot_bot_id == "B0000000000", "Slack IDs not parsed");
    require(cfg.slack_app_token.value() == "xapp-REPLACE_ME", "app token not parsed");
    require(cfg.slack_bot_token.value() == "xoxb-REPLACE_ME", "bot token not parsed");
    require(cfg.speech_server_url == "http://192.168.1.10:8088", "speech URL not parsed");
    require(cfg.state_dir == "/tmp/dot#state", "quoted hash treated as comment");
    require(cfg.double_tap_window_ms == 450 && cfg.log_level == LogLevel::Debug, "runtime/hardware settings not parsed");

    const auto overridden = parse_config_toml(valid_toml(), [](std::string_view name) -> std::optional<std::string> {
        if (name == "SLACK_APP_TOKEN") return "xapp-env";
        if (name == "SLACK_BOT_TOKEN") return "xoxb-env";
        if (name == "SPEECH_SERVER_URL") return "https://speech.example.test";
        return std::nullopt;
    });
    require(overridden.ok(), "overridden config must parse");
    require(overridden.config->slack_app_token.value() == "xapp-env", "app override ignored");
    require(overridden.config->slack_bot_token.value() == "xoxb-env", "bot override ignored");
    require(overridden.config->speech_server_url == "https://speech.example.test", "URL override ignored");
    const auto empty_env = parse_config_toml(valid_toml(), [](std::string_view) { return std::optional<std::string>(""); });
    require(empty_env.ok() && empty_env.config->slack_app_token.value() == "xapp-REPLACE_ME" &&
            empty_env.config->slack_bot_token.value() == "xoxb-REPLACE_ME" &&
            empty_env.config->speech_server_url == cfg.speech_server_url, "empty overrides must be ignored");
}

void config_accepts_user_token_from_toml_and_env() {
    const auto parsed = parse_config_toml(replacing(valid_toml(), "xoxb-REPLACE_ME", "xoxp-REPLACE_ME"));
    require(parsed.ok() && parsed.error.empty(), "xoxp TOML token must pass validation");
    require(parsed.config->slack_bot_token.value() == "xoxp-REPLACE_ME", "user token not parsed");

    const auto overridden = parse_config_toml(valid_toml(), [](std::string_view name) -> std::optional<std::string> {
        if (name == "SLACK_BOT_TOKEN") return "xoxp-env";
        return std::nullopt;
    });
    require(overridden.ok() && overridden.error.empty(), "xoxp env token must pass validation");
    require(overridden.config->slack_bot_token.value() == "xoxp-env", "user token override ignored");
}

void config_speech_voice_defaults_validates_and_allows_optional_server() {
    const auto defaults = parse_config_toml(valid_toml());
    require(defaults.ok() && defaults.config->tts_voice == "ermil.gpu", "TTS voice must default to ermil.gpu");
    const std::string speech = "[speech]\n tts_voice = \"Voice_2.test-1\"\n";
    const auto custom = parse_config_toml(replacing(valid_toml(), "[speech]", speech));
    require(custom.ok() && custom.config->tts_voice == "Voice_2.test-1", "custom TTS voice must parse");
    for (const auto& voice : {std::string("a"), std::string(40, 'z')}) {
        require(parse_config_toml(replacing(valid_toml(), "[speech]", "[speech]\n tts_voice = \"" + voice + "\"\n")).ok(),
                "inclusive TTS voice length boundaries must pass");
    }
    for (const auto& voice : {std::string(""), std::string("bad;voice"), std::string("bad voice"),
                              std::string("голос"), std::string(41, 'z')}) {
        const auto invalid = parse_config_toml(replacing(valid_toml(), "[speech]", "[speech]\n tts_voice = \"" + voice + "\"\n"));
        require(!invalid.ok() && invalid.error.starts_with("speech.tts_voice"), "invalid TTS voices must fail validation");
    }
    for (const auto& input : {
            replacing(valid_toml(), "http://192.168.1.10:8088", ""),
            replacing(valid_toml(), "server_url = \"http://192.168.1.10:8088\"", ""),
            replacing(valid_toml(), "[speech]\n server_url = \"http://192.168.1.10:8088\"", "")}) {
        const auto parsed = parse_config_toml(input);
        require(parsed.ok() && parsed.config->speech_server_url.empty() && parsed.config->tts_voice == "ermil.gpu",
                "empty/omitted server URL or speech section must allow native TTS");
    }
}

void config_rejects_bad_token_prefix_without_leaking_secret() {
    const auto res = parse_config_toml(replacing(valid_toml(), "xapp-REPLACE_ME", "bad-secret-value-999"));
    require(!res.ok() && !res.error.empty(), "bad app token must fail validation");
    require(res.error.find("bad-secret-value-999") == std::string::npos, "validation error leaked secret");
    const auto bot_res = parse_config_toml(replacing(valid_toml(), "xoxb-REPLACE_ME", "wrong-secret-token"));
    require(!bot_res.ok(), "bad bot token must fail validation");
    require(bot_res.error == "slack.bot_token must start with xoxb- or xoxp-", "bot token prefix error mismatch");
    require(bot_res.error.find("wrong-secret-token") == std::string::npos, "bot validation error leaked secret");
}

void config_rejects_out_of_range_double_tap_window() {
    for (const auto value : {"50", "149", "1001"}) {
        const auto res = parse_config_toml(replacing(valid_toml(), "450", value));
        require(!res.ok(), "out-of-range double tap window must fail");
    }
    for (const auto value : {"150", "1000"}) {
        require(parse_config_toml(replacing(valid_toml(), "450", value)).ok(), "inclusive boundary must pass");
    }
}

void config_rejects_malformed_input() {
    for (const auto suffix : {"\n[unknown]\n", "\n[runtime]\n", "\nunknown = \"value\"\n",
                              "\nstate_dir = \"duplicate\"\n", "\nnot-an-assignment\n"}) {
        require(!parse_config_toml(valid_toml() + suffix).ok(), "invalid syntax must fail");
    }
    for (const auto value : {"\"450\"", "450junk", "", "99999999999999999", "0450", "+-450"}) {
        require(!parse_config_toml(replacing(valid_toml(), "450", value)).ok(), "invalid integer must fail");
    }
    for (const auto value : {"unquoted", "\"unterminated", "\"extra\"junk\"", "\"bad\\q\""}) {
        require(!parse_config_toml(replacing(valid_toml(), "\"/tmp/dot#state\"", value)).ok(), "invalid string must fail");
    }
    require(!parse_config_toml(replacing(valid_toml(), "C0000000000", "")).ok(), "empty channel must fail");
    require(!parse_config_toml(replacing(valid_toml(), "B0000000000", "")).ok(), "empty bot ID must fail");
    require(!parse_config_toml(replacing(valid_toml(), "xoxb-REPLACE_ME", "wrong")).ok(), "bad bot prefix must fail");
    require(!parse_config_toml(replacing(valid_toml(), "http://192.168.1.10:8088", "ftp://invalid")).ok(), "bad URL must fail");
    require(!parse_config_toml(replacing(valid_toml(), "\"debug\"", "\"verbose\"")).ok(), "unknown log level must fail");
    require(!parse_config_toml("").ok(), "missing required fields must fail");
}

void config_defaults_and_escapes() {
    const auto res = parse_config_toml(R"toml([slack]
channel_id = "C0000000000"
dot_bot_id = "B0000000000"
app_token = "xapp-REPLACE_ME"
bot_token = "xoxb-REPLACE_ME"
[speech]
server_url = "https://speech.example.test"
)toml");
    require(res.ok(), "optional sections may be omitted");
    require(res.config->state_dir == "/data/opt/dot-station/state" && res.config->double_tap_window_ms == 400 &&
            res.config->log_level == LogLevel::Info, "defaults must be preserved");
    const auto escaped = parse_config_toml(replacing(valid_toml(), "/tmp/dot#state", R"(/tmp/\"dot\"\\state)"));
    require(escaped.ok() && escaped.config->state_dir == "/tmp/\"dot\"\\state", "string escapes must decode");
}

void config_ca_bundle_path_parses_overrides_and_defaults() {
    const auto text = valid_toml() + "ca_bundle_path = \"/tmp/custom-ca.pem\"\n";
    const auto parsed = parse_config_toml(text);
    require(parsed.ok() && parsed.config->ca_bundle_path == "/tmp/custom-ca.pem", "runtime CA path must parse");
    const auto overridden = parse_config_toml(text, [](std::string_view name) -> std::optional<std::string> {
        if (name == "SSL_CERT_FILE") return "/tmp/env-ca.pem";
        return std::nullopt;
    });
    require(overridden.ok() && overridden.config->ca_bundle_path == "/tmp/env-ca.pem", "SSL_CERT_FILE must override TOML");
    const auto empty_env = parse_config_toml(text, [](std::string_view) { return std::optional<std::string>(""); });
    require(empty_env.ok() && empty_env.config->ca_bundle_path == "/tmp/custom-ca.pem", "empty CA override must be ignored");
#ifdef __APPLE__
    const std::string default_path = "/etc/ssl/cert.pem";
#else
    const std::string default_path = "/system/vendor/quasar/ca-certificates.crt";
#endif
    for (const auto& input : {valid_toml(), valid_toml() + "ca_bundle_path = \"\"\n"}) {
        const auto defaults = parse_config_toml(input);
        require(defaults.ok() && defaults.config->ca_bundle_path == default_path, "empty or omitted CA path must use platform default");
    }
}

void config_router_fields_parse_default_and_reject_invalid_values() {
    const auto defaults = parse_config_toml(valid_toml());
    require(defaults.ok() && defaults.config->uniproxy_proxy_port == 18080 &&
            defaults.config->uniproxy_upstream_url == "wss://uniproxy.alice.yandex.net/uni.ws" &&
            defaults.config->classifier_url.empty(), "omitted router section must preserve defaults");
    const auto empty = parse_config_toml(valid_toml() + "\n[router]\n");
    require(empty.ok() && empty.config->uniproxy_proxy_port == 18080 && empty.config->classifier_url.empty(),
            "empty router section must preserve defaults");
    const auto text = valid_toml() + R"toml(
[router]
uniproxy_proxy_port = 19090
uniproxy_upstream_url = "wss://upstream.example.test/uni.ws"
classifier_url = "http://127.0.0.1:8088/v1/route"
)toml";
    const auto parsed = parse_config_toml(text);
    require(parsed.ok() && parsed.config->uniproxy_proxy_port == 19090 &&
            parsed.config->uniproxy_upstream_url == "wss://upstream.example.test/uni.ws" &&
            parsed.config->classifier_url == "http://127.0.0.1:8088/v1/route", "all router fields must parse");
    for (const auto port : {"1024", "65535"}) {
        require(parse_config_toml(replacing(text, "19090", port)).ok(), "inclusive proxy port boundaries must pass");
    }
    for (const auto port : {"0", "1023", "65536", "-1", "999999999999999", "19090junk", "019090", "\"19090\""}) {
        require(!parse_config_toml(replacing(text, "19090", port)).ok(), "invalid proxy ports must fail");
    }
    for (const auto url : {"http://upstream.test", "ws://upstream.test", "https://upstream.test", ""}) {
        require(!parse_config_toml(replacing(text, "wss://upstream.example.test/uni.ws", url)).ok(),
                "upstream must require wss scheme");
    }
    require(parse_config_toml(replacing(text, "http://127.0.0.1:8088/v1/route", "")).ok(),
            "empty classifier URL must be optional");
    require(!parse_config_toml(replacing(text, "http://127.0.0.1:8088/v1/route", "https://classifier.test")).ok(),
            "classifier must require http scheme");
}

void logger_filters_by_level_and_formats() {
    std::ostringstream out;
    Logger logger(out, LogLevel::Warn);
    logger.info("bridge", "ignored");
    require(out.str().empty(), "info must be filtered");
    logger.warn("bridge", "reconnecting");
    require(out.str() == "[WARN] [bridge] reconnecting\n", "warn format mismatch");
    logger.set_level(LogLevel::Debug);
    logger.debug("core", "ready");
    logger.error("core", "failed");
    require(out.str() == "[WARN] [bridge] reconnecting\n[DEBUG] [core] ready\n[ERROR] [core] failed\n", "level change or format mismatch");
}

} // namespace

int main() {
    struct Test { const char* name; void (*run)(); };
    const Test tests[] = {
        {"Secret.MasksOnStreamAndMasked", secret_masks_on_stream_and_masked},
        {"Secret.CopyAndMove", secret_copy_and_move},
        {"Config.ParsesValidTomlAndAppliesEnvOverrides", config_parses_valid_toml_and_applies_env_overrides},
        {"Config.AcceptsUserTokenFromTomlAndEnv", config_accepts_user_token_from_toml_and_env},
        {"Config.SpeechVoiceDefaultsValidatesAndAllowsOptionalServer", config_speech_voice_defaults_validates_and_allows_optional_server},
        {"Config.RejectsBadTokenPrefixWithoutLeakingSecret", config_rejects_bad_token_prefix_without_leaking_secret},
        {"Config.RejectsOutOfRangeDoubleTapWindow", config_rejects_out_of_range_double_tap_window},
        {"Config.RejectsMalformedInput", config_rejects_malformed_input},
        {"Config.DefaultsAndEscapes", config_defaults_and_escapes},
        {"Config.CaBundlePathParsesOverridesAndDefaults", config_ca_bundle_path_parses_overrides_and_defaults},
        {"Config.RouterFieldsParseDefaultAndRejectInvalidValues", config_router_fields_parse_default_and_reject_invalid_values},
        {"Logger.FiltersByLevelAndFormats", logger_filters_by_level_and_formats},
    };
    int failed = 0;
    for (const auto& test : tests) {
        try {
            test.run();
            std::cout << "[PASS] " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failed;
            std::cerr << "[FAIL] " << test.name << ": " << error.what() << '\n';
        }
    }
    std::cout << std::size(tests) << " tests, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}

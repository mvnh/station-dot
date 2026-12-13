#include "router/uniproxy_protocol.hpp"

#include <nlohmann/json.hpp>

namespace dot_station::router {

std::optional<std::string> extract_uniproxy_asr_utterance(std::string_view json_text) {
    const auto json = nlohmann::json::parse(json_text, nullptr, false);
    if (!json.is_object()) return std::nullopt;
    const auto directive = json.find("directive");
    if (directive == json.end() || !directive->is_object()) return std::nullopt;
    const auto header = directive->find("header");
    const auto payload = directive->find("payload");
    if (header == directive->end() || !header->is_object() ||
        payload == directive->end() || !payload->is_object()) return std::nullopt;
    const auto ns = header->find("namespace");
    const auto name = header->find("name");
    if (ns == header->end() || *ns != "ASR" || name == header->end() || *name != "Result") return std::nullopt;
    const auto final = payload->find("endOfUtt");
    if (final == payload->end() || !final->is_boolean() || !final->get<bool>()) return std::nullopt;
    const auto recognition = payload->find("recognition");
    if (recognition == payload->end() || !recognition->is_array() || recognition->empty() ||
        !(*recognition)[0].is_object()) return std::nullopt;
    const auto& hypothesis = (*recognition)[0];
    const auto normalized = hypothesis.find("normalized");
    if (normalized != hypothesis.end() && normalized->is_string() && !normalized->get_ref<const std::string&>().empty()) {
        return normalized->get<std::string>();
    }
    const auto words = hypothesis.find("words");
    if (words == hypothesis.end() || !words->is_array() || words->empty()) return std::nullopt;
    std::string utterance;
    bool first = true;
    for (const auto& word : *words) {
        if (!word.is_object()) return std::nullopt;
        const auto value = word.find("value");
        if (value == word.end() || !value->is_string()) return std::nullopt;
        if (!first) utterance += ' ';
        utterance += value->get_ref<const std::string&>();
        first = false;
    }
    if (utterance.empty()) return std::nullopt;
    return utterance;
}

} // namespace dot_station::router

#include "router/uniproxy_protocol.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <limits>
#include <random>

namespace dot_station::router {
namespace {

std::optional<std::uint32_t> read_stream_id(const nlohmann::json& object) {
    const auto value = object.find("streamId");
    if (value == object.end() || !value->is_number_integer()) return std::nullopt;
    if (!value->is_number_unsigned() && value->get<std::int64_t>() < 0) return std::nullopt;
    const auto id = value->get<std::uint64_t>();
    if (id > std::numeric_limits<std::uint32_t>::max()) return std::nullopt;
    return static_cast<std::uint32_t>(id);
}

template <typename T>
void remember(std::unordered_set<T>& values, std::deque<T>& order, const T& value, std::size_t capacity) {
    if (capacity == 0 || values.contains(value)) return;
    if (values.size() == capacity) {
        values.erase(order.front());
        order.pop_front();
    }
    values.insert(value);
    order.push_back(value);
}

} // namespace

std::string generate_uuid_v4() {
    thread_local std::mt19937_64 generator(std::random_device{}());
    constexpr std::string_view hex = "0123456789abcdef";
    std::string uuid(36, '-');
    std::uint64_t bits = 0;
    unsigned digits = 0;
    for (std::size_t i = 0; i < uuid.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) continue;
        if (digits++ % 16 == 0) bits = generator();
        auto nibble = static_cast<unsigned>(bits & 0xf);
        if (i == 19) nibble = (nibble & 0x3) | 0x8;
        uuid[i] = hex[nibble];
        bits >>= 4;
    }
    uuid[14] = '4';
    return uuid;
}

std::string build_tts_generate_event(std::string_view message_id, std::string_view text,
                                     std::string_view voice, int sample_rate) {
    return nlohmann::json{{"event", {
        {"header", {{"namespace", "TTS"}, {"name", "Generate"}, {"messageId", message_id}}},
        {"payload", {{"text", text}, {"lang", "ru-RU"}, {"voice", voice},
                     {"format", "audio/x-pcm;bit=16;rate=" + std::to_string(sample_rate)},
                     {"quality", "UltraHigh"}}}
    }}}.dump();
}

std::string wrap_pcm16_as_wav(std::string_view pcm_bytes, std::uint32_t sample_rate, std::uint16_t channels) {
    std::string wav;
    wav.reserve(44 + pcm_bytes.size());
    const auto append_le = [&](std::uint32_t value, unsigned bytes) {
        for (unsigned i = 0; i < bytes; ++i) wav += static_cast<char>((value >> (i * 8)) & 0xff);
    };
    const auto data_size = static_cast<std::uint32_t>(pcm_bytes.size());
    wav += "RIFF";
    append_le(36 + data_size, 4);
    wav += "WAVEfmt ";
    append_le(16, 4);
    append_le(1, 2);
    append_le(channels, 2);
    append_le(sample_rate, 4);
    append_le(sample_rate * channels * 2, 4);
    append_le(channels * 2, 2);
    append_le(16, 2);
    wav += "data";
    append_le(data_size, 4);
    wav += pcm_bytes;
    return wav;
}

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

std::optional<UniproxyDirectiveInfo> parse_uniproxy_directive(std::string_view json_text) {
    const auto json = nlohmann::json::parse(json_text, nullptr, false);
    if (!json.is_object()) return std::nullopt;
    UniproxyDirectiveInfo info;
    const auto control = json.find("streamcontrol");
    if (control != json.end() && control->is_object()) {
        if (const auto id = read_stream_id(*control)) {
            info.is_stream_control = true;
            info.has_stream_id = true;
            info.stream_id = *id;
            return info;
        }
    }
    const auto directive = json.find("directive");
    if (directive == json.end() || !directive->is_object()) return std::nullopt;
    const auto header = directive->find("header");
    if (header == directive->end() || !header->is_object()) return std::nullopt;
    const auto read_string = [&](const char* key, std::string& destination) {
        const auto value = header->find(key);
        if (value != header->end() && value->is_string()) destination = value->get<std::string>();
    };
    read_string("namespace", info.ns);
    read_string("name", info.name);
    read_string("refMessageId", info.ref_message_id);
    if (const auto id = read_stream_id(*header)) {
        info.has_stream_id = true;
        info.stream_id = *id;
    }
    info.final_asr_utterance = extract_uniproxy_asr_utterance(json_text);
    return info;
}

SuppressionTracker::SuppressionTracker(std::size_t max_tracked) : max_tracked_(max_tracked) {}

void SuppressionTracker::suppress_ref(std::string_view ref_message_id, std::int64_t now_ms, int window_ms) {
    if (now_ms > 0) suppress_tts_until_ms_ = now_ms + window_ms;
    if (!ref_message_id.empty()) remember(suppressed_refs_, ref_order_, std::string(ref_message_id), max_tracked_);
}

bool SuppressionTracker::should_suppress_text(const UniproxyDirectiveInfo& info, std::int64_t now_ms) {
    if (info.is_stream_control && info.has_stream_id) {
        if (suppressed_streams_.erase(info.stream_id) == 0) return false;
        std::erase(stream_order_, info.stream_id);
        return true;
    }
    // maind must see ASR completion to leave its listening state.
    if (info.ns == "ASR") return false;
    if (now_ms > 0 && now_ms < suppress_tts_until_ms_ && info.ns == "TTS") {
        if (info.has_stream_id) remember(suppressed_streams_, stream_order_, info.stream_id, max_tracked_);
        return true;
    }
    if (!info.ref_message_id.empty() && suppressed_refs_.contains(info.ref_message_id)) {
        if (info.has_stream_id) remember(suppressed_streams_, stream_order_, info.stream_id, max_tracked_);
        return true;
    }
    return false;
}

bool SuppressionTracker::should_suppress_binary(std::string_view binary_payload) const {
    if (binary_payload.size() < 4 || suppressed_streams_.empty()) return false;
    std::uint32_t stream_id = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        stream_id = (stream_id << 8) | static_cast<unsigned char>(binary_payload[i]);
    }
    return suppressed_streams_.contains(stream_id);
}

} // namespace dot_station::router

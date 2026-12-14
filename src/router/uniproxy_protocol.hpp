#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

namespace dot_station::router {

std::string generate_uuid_v4();
std::string build_tts_generate_event(std::string_view message_id, std::string_view text,
                                     std::string_view voice = "zahar", int sample_rate = 48000);
std::string wrap_pcm16_as_wav(std::string_view pcm_bytes, std::uint32_t sample_rate = 48000,
                             std::uint16_t channels = 1);

std::optional<std::string> extract_uniproxy_asr_utterance(std::string_view json_text);

struct UniproxyDirectiveInfo {
    std::string ns;
    std::string name;
    std::string ref_message_id;
    std::uint32_t stream_id = 0;
    bool has_stream_id = false;
    bool is_stream_control = false;
    std::optional<std::string> final_asr_utterance;
};

std::optional<UniproxyDirectiveInfo> parse_uniproxy_directive(std::string_view json_text);

class SuppressionTracker {
public:
    explicit SuppressionTracker(std::size_t max_tracked = 32);

    void suppress_ref(std::string_view ref_message_id, std::int64_t now_ms = 0, int window_ms = 5000);
    bool should_suppress_text(const UniproxyDirectiveInfo& info, std::int64_t now_ms = 0);
    bool should_suppress_binary(std::string_view binary_payload) const;

private:
    const std::size_t max_tracked_;
    std::int64_t suppress_tts_until_ms_ = 0;
    std::unordered_set<std::string> suppressed_refs_;
    std::deque<std::string> ref_order_;
    std::unordered_set<std::uint32_t> suppressed_streams_;
    std::deque<std::uint32_t> stream_order_;
};

} // namespace dot_station::router

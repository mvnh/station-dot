#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace dot_station::router {

std::optional<std::string> extract_uniproxy_asr_utterance(std::string_view json_text);

} // namespace dot_station::router

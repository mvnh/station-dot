#pragma once

#include <string>
#include <string_view>

namespace dot_station::bridge {

std::string clean_for_speech(std::string_view slack_text);

} // namespace dot_station::bridge

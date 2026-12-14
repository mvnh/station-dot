#pragma once

#include <string>
#include <string_view>

namespace dot_station::bridge {

std::string clean_for_speech(std::string_view slack_text);
bool is_interim_status(std::string_view raw_or_cleaned_text);

} // namespace dot_station::bridge

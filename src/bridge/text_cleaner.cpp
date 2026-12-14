#include "bridge/text_cleaner.hpp"

namespace dot_station::bridge {
namespace {

char ascii_lower(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

bool starts_with_wait_marker(std::string_view text) {
    constexpr std::string_view marker = "[wait]";
    if (text.size() < marker.size()) return false;
    for (std::size_t i = 0; i < marker.size(); ++i) {
        if (ascii_lower(text[i]) != marker[i]) return false;
    }
    return true;
}

bool contains_wait_marker(std::string_view text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (starts_with_wait_marker(text.substr(i))) return true;
    }
    return false;
}

std::string strip_wait_markers(std::string_view text) {
    std::string result;
    for (std::size_t i = 0; i < text.size();) {
        if (starts_with_wait_marker(text.substr(i))) {
            result.push_back(' ');
            i += 6;
        } else {
            result.push_back(text[i++]);
        }
    }
    return result;
}

std::string drop_code_blocks(std::string_view text) {
    std::string result;
    while (!text.empty()) {
        const auto opening = text.find("```");
        if (opening == std::string_view::npos) {
            result.append(text);
            break;
        }
        result.append(text.substr(0, opening));
        text.remove_prefix(opening + 3);
        const auto closing = text.find("```");
        if (closing == std::string_view::npos) {
            result.append(text);
            break;
        }
        result.push_back(' ');
        text.remove_prefix(closing + 3);
    }
    return result;
}

std::string parse_tokens(std::string_view text) {
    std::string result;
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == '<') {
            const auto end = text.find('>', i + 1);
            if (end != std::string_view::npos) {
                const auto token = text.substr(i + 1, end - i - 1);
                const auto bar = token.find('|');
                const bool link = token.starts_with("http://") || token.starts_with("https://") ||
                                  token.starts_with("mailto:");
                if (link || token.starts_with("#C")) {
                    if (bar != std::string_view::npos) {
                        result.append(token.substr(bar + 1));
                    } else {
                        result.push_back(' ');
                    }
                } else if (token.starts_with("@U") && bar == std::string_view::npos) {
                    result.push_back(' ');
                } else {
                    result.append(text.substr(i, end - i + 1));
                }
                i = end + 1;
                continue;
            }
        }
        result.push_back(text[i++]);
    }
    return result;
}

std::string decode_entities(std::string_view text) {
    std::string result;
    for (std::size_t i = 0; i < text.size();) {
        const auto remaining = text.substr(i);
        if (remaining.starts_with("&amp;")) {
            result.push_back('&');
            i += 5;
        } else if (remaining.starts_with("&lt;")) {
            result.push_back('<');
            i += 4;
        } else if (remaining.starts_with("&gt;")) {
            result.push_back('>');
            i += 4;
        } else {
            result.push_back(text[i++]);
        }
    }
    return result;
}

std::string strip_markdown(std::string_view text) {
    std::string result;
    bool line_start = true;
    for (std::size_t i = 0; i < text.size();) {
        const char c = text[i];
        if (line_start && c == '#') {
            while (i < text.size() && text[i] == '#') ++i;
            continue;
        }
        if (c == '\n' || c == '\r') {
            line_start = true;
        } else if (c != ' ' && c != '\t') {
            line_start = false;
        }
        if (c == '`' || c == '*') {
            ++i;
        } else if (text.substr(i).starts_with("__")) {
            i += 2;
        } else {
            result.push_back(c);
            ++i;
        }
    }
    return result;
}

std::string collapse_whitespace(std::string_view text) {
    std::string result;
    bool space_pending = false;
    for (const char c : text) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            space_pending = !result.empty();
        } else {
            if (space_pending) result.push_back(' ');
            result.push_back(c);
            space_pending = false;
        }
    }
    return result;
}

std::string normalize_status_text(std::string_view text) {
    std::string result;
    for (std::size_t i = 0; i < text.size();) {
        const auto start = i;
        const auto byte = static_cast<unsigned char>(text[i++]);
        unsigned codepoint = byte;
        const unsigned length = byte >= 0xc2 && byte <= 0xdf ? 2 :
                                byte >= 0xe0 && byte <= 0xef ? 3 :
                                byte >= 0xf0 && byte <= 0xf4 ? 4 : 1;
        if (length > 1 && start + length <= text.size()) {
            unsigned decoded = byte & (0x7f >> length);
            unsigned consumed = 1;
            while (consumed < length) {
                const auto next = static_cast<unsigned char>(text[start + consumed]);
                if ((next & 0xc0) != 0x80) break;
                decoded = (decoded << 6) | (next & 0x3f);
                ++consumed;
            }
            if (consumed == length) {
                codepoint = decoded;
                i = start + length;
            }
        }
        if (codepoint >= 0x0410 && codepoint <= 0x042f) codepoint += 0x20;
        if (codepoint == 0x0401 || codepoint == 0x0451) codepoint = 0x0435;
        const bool punctuation = (codepoint >= '!' && codepoint <= '/') ||
                                 (codepoint >= ':' && codepoint <= '@') ||
                                 (codepoint >= '[' && codepoint <= '`') ||
                                 (codepoint >= '{' && codepoint <= '~') ||
                                 codepoint == 0x00ab || codepoint == 0x00bb ||
                                 (codepoint >= 0x2000 && codepoint <= 0x206f) ||
                                 (codepoint >= 0x2e00 && codepoint <= 0x2e7f);
        if (punctuation || codepoint == 0x00a0) {
            result.push_back(' ');
        } else if (codepoint < 0x80) {
            result.push_back(ascii_lower(static_cast<char>(codepoint)));
        } else if (codepoint >= 0x0430 && codepoint <= 0x044f) {
            result.push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
            result.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
        } else {
            result.append(text.substr(start, i - start));
        }
    }
    return collapse_whitespace(result);
}

} // namespace

std::string clean_for_speech(std::string_view slack_text) {
    return collapse_whitespace(strip_wait_markers(
        strip_markdown(decode_entities(parse_tokens(drop_code_blocks(slack_text))))));
}

bool is_interim_status(std::string_view raw_or_cleaned_text) {
    if (contains_wait_marker(raw_or_cleaned_text)) return true;
    const auto phrase = normalize_status_text(raw_or_cleaned_text);
    for (const auto stub : {"секунду", "секундочку", "минуту", "минутку", "одну секунду",
                            "одну минуту", "подожди", "подождите", "сейчас", "момент",
                            "проверяю", "смотрю", "ищу"}) {
        if (phrase == stub) return true;
    }
    for (const auto stem : {"сейчас провер", "сейчас перепровер", "сейчас свер", "сейчас посмотр",
                            "сейчас уточн", "сейчас найду", "сейчас гляну", "вернусь с",
                            "пришлю результат", "уже проверяю", "уже смотрю"}) {
        if (phrase.find(stem) != std::string::npos) return true;
    }
    return false;
}

} // namespace dot_station::bridge

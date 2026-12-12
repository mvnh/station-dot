#include "bridge/text_cleaner.hpp"

namespace dot_station::bridge {
namespace {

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

} // namespace

std::string clean_for_speech(std::string_view slack_text) {
    return collapse_whitespace(strip_markdown(decode_entities(parse_tokens(drop_code_blocks(slack_text)))));
}

} // namespace dot_station::bridge

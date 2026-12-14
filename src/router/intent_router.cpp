#include "router/intent_router.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace dot_station::router {
namespace {

bool whitespace(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && whitespace(text.front())) text.remove_prefix(1);
    while (!text.empty() && whitespace(text.back())) text.remove_suffix(1);
    return text;
}

// These case mappings preserve UTF-8 byte lengths, so offsets also index the original text.
std::string lower(std::string_view text) {
    std::string result(text);
    for (std::size_t i = 0; i < result.size(); ++i) {
        const auto first = static_cast<unsigned char>(result[i]);
        if (first >= 'A' && first <= 'Z') result[i] += 'a' - 'A';
        else if (first == 0xd0 && i + 1 < result.size()) {
            const auto second = static_cast<unsigned char>(result[i + 1]);
            if (second == 0x81) { // Ё → ё
                result[i] = static_cast<char>(0xd1);
                result[++i] = static_cast<char>(0x91);
            } else if (second >= 0x90 && second <= 0xaf) { // А..Я → а..я
                result[i] = static_cast<char>(second < 0xa0 ? 0xd0 : 0xd1);
                result[++i] = static_cast<char>(second < 0xa0 ? second + 0x20 : second - 0x20);
            }
        }
    }
    return result;
}

bool wake_separator(unsigned char c) {
    return whitespace(c) || c == ',' || c == ':' || c == '!' || c == '.';
}

bool payload_separator(unsigned char c) {
    return whitespace(c) || c == ',' || c == ':' || c == '-';
}

bool word_boundary(unsigned char c) {
    // Non-ASCII bytes may belong to a Cyrillic word and are not word boundaries.
    return whitespace(c) || c == ',' || c == ':' || c == '.' || c == '!' ||
           c == '?' || c == ';' || c == '-' || c == '(' || c == ')';
}

} // namespace

IntentRouter::IntentRouter(IRouteClassifier* classifier, int classifier_timeout_ms)
    : classifier_(classifier), classifier_timeout_ms_(std::clamp(classifier_timeout_ms, 50, 800)) {}

RouteDecision IntentRouter::route(std::string_view utterance, bool in_follow_up) const {
    const auto trimmed = trim(utterance);
    if (trimmed.empty()) return {RouteTarget::Alice, RouteSource::FailOpenDefault, "", "empty utterance"};
    const auto folded = lower(trimmed);
    std::string_view matched(folded);
    constexpr std::string_view wake_word = "алиса";
    if (matched.starts_with(wake_word) && matched.size() > wake_word.size() &&
        wake_separator(matched[wake_word.size()])) {
        matched.remove_prefix(wake_word.size());
        while (!matched.empty() && wake_separator(matched.front())) matched.remove_prefix(1);
    }

    constexpr std::array<std::string_view, 7> dot_forms{
        "дот", "дота", "доту", "дотом", "доте", "дотик", "дотику"
    };
    constexpr std::array<std::string_view, 5> fillers{"чтобы", "чтоб", "пусть", "пожалуйста", "плиз"};
    for (std::size_t pos = 0; pos < matched.size(); ++pos) {
        if (pos > 0 && !word_boundary(matched[pos - 1])) continue;
        for (const auto form : dot_forms) {
            if (!matched.substr(pos).starts_with(form)) continue;
            const auto end = pos + form.size();
            if (end < matched.size() && !word_boundary(matched[end])) continue;
            auto suffix = matched.substr(end);
            while (true) {
                while (!suffix.empty() && payload_separator(suffix.front())) suffix.remove_prefix(1);
                const auto filler = std::find_if(fillers.begin(), fillers.end(), [&](auto word) {
                    return suffix.starts_with(word) &&
                           (suffix.size() == word.size() || word_boundary(suffix[word.size()]));
                });
                if (filler == fillers.end()) break;
                suffix.remove_prefix(filler->size());
            }
            const auto payload = suffix.empty() ? matched : suffix;
            const auto offset = static_cast<std::size_t>(payload.data() - folded.data());
            return {RouteTarget::Dot, RouteSource::ExplicitDotRule, std::string(trimmed.substr(offset)),
                    "explicit dot mention"};
        }
    }

    constexpr std::array<std::string_view, 11> household_phrases{
        "включи свет", "выключи свет", "поставь таймер", "поставь будильник", "отмени таймер",
        "отмени будильник", "какая погода", "сколько времени", "который час", "следующий трек", "предыдущий трек"
    };
    constexpr std::array<std::string_view, 6> household_commands{
        "громче", "тише", "стоп", "хватит", "пауза", "продолжи"
    };
    const auto household = std::any_of(household_phrases.begin(), household_phrases.end(), [&](auto phrase) {
        return matched.find(phrase) != std::string_view::npos;
    }) || std::any_of(household_commands.begin(), household_commands.end(), [&](auto command) {
        return matched.starts_with(command) &&
               (matched.size() == command.size() || word_boundary(matched[command.size()]));
    });
    if (household) {
        return {RouteTarget::Alice, RouteSource::ExplicitAliceRule, std::string(trimmed), "household fast-path"};
    }
    if (in_follow_up) {
        constexpr std::array<std::string_view, 8> exit_phrases{
            "спасибо", "благодарю", "всё", "все", "пока", "отбой", "не надо", "достаточно"
        };
        const auto closing = std::any_of(exit_phrases.begin(), exit_phrases.end(), [&](auto phrase) {
            return matched.starts_with(phrase) &&
                   (matched.size() == phrase.size() || word_boundary(matched[phrase.size()]));
        });
        if (closing) {
            return {RouteTarget::Alice, RouteSource::ExplicitAliceRule, std::string(trimmed), "follow-up exit"};
        }
        return {RouteTarget::Dot, RouteSource::FollowUpContinuation, std::string(trimmed), "follow-up window"};
    }
    if (!classifier_) {
        return {RouteTarget::Alice, RouteSource::FailOpenDefault, std::string(trimmed), "no classifier"};
    }
    ClassifierResult result;
    try { result = classifier_->classify(trimmed, classifier_timeout_ms_); }
    catch (...) { result.ok = false; }
    if (!result.ok) {
        return {RouteTarget::Alice, RouteSource::FailOpenDefault, std::string(trimmed), "classifier unavailable"};
    }
    return {result.target, RouteSource::Classifier, std::string(trimmed), std::move(result.reason)};
}

} // namespace dot_station::router

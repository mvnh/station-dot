#include "router/intent_router.hpp"
#include "router/hashed_ml_classifier.hpp"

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

std::string normalize_rule_text(std::string_view text) {
    const auto tokens = tokenize_for_ml(text);
    std::string normalized;
    for (std::size_t i = !tokens.empty() && tokens.front() == "алиса" ? 1 : 0; i < tokens.size(); ++i) {
        if (!normalized.empty()) normalized += ' ';
        normalized += tokens[i];
    }
    return normalized;
}

bool starts_phrase(std::string_view text, std::string_view phrase) {
    return text.starts_with(phrase) && (text.size() == phrase.size() || text[phrase.size()] == ' ');
}

RouteDecision classified_decision(std::string_view trimmed, ClassifierResult result) {
    if (!result.ok) {
        return {RouteTarget::Alice, RouteSource::FailOpenDefault, std::string(trimmed), "classifier unavailable", false};
    }
    if (result.target == RouteTarget::Dot && result.is_explicit_dot) {
        if (is_bare_dot_invocation(trimmed)) {
            return {RouteTarget::Dot, RouteSource::ExplicitDotRule, "", "bare dot invocation", true};
        }
        auto forwarded_text = strip_explicit_dot_wrapper(trimmed);
        if (forwarded_text.empty()) forwarded_text = std::string(trimmed);
        return {RouteTarget::Dot, RouteSource::ExplicitDotRule, std::move(forwarded_text), std::move(result.reason), false};
    }
    return {result.target, RouteSource::Classifier, std::string(trimmed), std::move(result.reason), false};
}

} // namespace

IntentRouter::IntentRouter(IRouteClassifier* classifier, int classifier_timeout_ms)
    : classifier_(classifier), classifier_timeout_ms_(std::clamp(classifier_timeout_ms, 50, 800)) {}

RouteDecision IntentRouter::route(std::string_view utterance, bool in_follow_up, bool awaiting_dot,
                                  bool has_unread) const {
    const auto trimmed = trim(utterance);
    if (trimmed.empty()) return {RouteTarget::Alice, RouteSource::FailOpenDefault, "", "empty utterance", false};

    if (has_unread && !in_follow_up && !awaiting_dot) {
        const auto normalized = normalize_rule_text(trimmed);
        constexpr std::array<std::string_view, 5> clear_phrases{
            "очисти уведомления", "удали уведомления", "сбрось уведомления", "пропусти уведомления", "убери уведомления"
        };
        if (std::any_of(clear_phrases.begin(), clear_phrases.end(), [&](auto phrase) {
                return starts_phrase(normalized, phrase);
            })) {
            return {RouteTarget::Dot, RouteSource::ExplicitDotRule, "", "clear notifications", false, false, true};
        }
        constexpr std::array<std::string_view, 10> read_phrases{
            "слушаю", "да дот", "давай послушаем", "что случилось", "че случилось", "чего случилось",
            "что там", "что нового", "прочитай", "озвучь"
        };
        constexpr std::array<std::string_view, 6> read_substrings{
            "прочитай уведомлен", "какие уведомлен", "что написал дот", "что прислал дот",
            "что пришло от дота", "уведомления от дота"
        };
        if (normalized == "да" || std::any_of(read_phrases.begin(), read_phrases.end(), [&](auto phrase) {
                return starts_phrase(normalized, phrase);
            }) || std::any_of(read_substrings.begin(), read_substrings.end(), [&](auto phrase) {
                return normalized.find(phrase) != std::string::npos;
            })) {
            return {RouteTarget::Dot, RouteSource::ExplicitDotRule, "", "read notifications", false, true, false};
        }
    }

    const auto classify = [&] {
        try { return classifier_->classify(trimmed, classifier_timeout_ms_); }
        catch (...) { return ClassifierResult{}; }
    };
    if (awaiting_dot) {
        const auto normalized = normalize_rule_text(trimmed);
        constexpr std::array<std::string_view, 7> cancellations{
            "отмена", "отбой", "не надо", "хватит", "стоп", "ничего", "забудь"
        };
        if (std::any_of(cancellations.begin(), cancellations.end(), [&](auto phrase) {
                return starts_phrase(normalized, phrase);
            })) {
            return {RouteTarget::Alice, RouteSource::ExplicitAliceRule, "", "awaiting dot cancelled",
                    false, false, false, true};
        }
        return {RouteTarget::Dot, RouteSource::ExplicitDotRule, std::string(trimmed), "awaiting dot task", false};
    }
    if (in_follow_up) {
        const auto normalized = normalize_rule_text(trimmed);
        constexpr std::array<std::string_view, 11> household_phrases{
            "включи свет", "выключи свет", "поставь таймер", "поставь будильник", "отмени таймер",
            "отмени будильник", "какая погода", "сколько времени", "который час", "следующий трек", "предыдущий трек"
        };
        constexpr std::array<std::string_view, 6> household_commands{
            "громче", "тише", "стоп", "хватит", "пауза", "продолжи"
        };
        const auto household = std::any_of(household_phrases.begin(), household_phrases.end(), [&](auto phrase) {
            const auto pos = normalized.find(phrase);
            return pos != std::string::npos && (pos == 0 || normalized[pos - 1] == ' ') &&
                   starts_phrase(std::string_view(normalized).substr(pos), phrase);
        }) || std::any_of(household_commands.begin(), household_commands.end(), [&](auto command) {
            return starts_phrase(normalized, command);
        });
        if (household) {
            if (classifier_) {
                auto result = classify();
                if (result.ok && result.target == RouteTarget::Dot && result.is_explicit_dot) {
                    return classified_decision(trimmed, std::move(result));
                }
            }
            return {RouteTarget::Alice, RouteSource::ExplicitAliceRule, std::string(trimmed), "household fast-path", false};
        }
        // tokenize_for_ml folds both «всё» and «все» to «все».
        constexpr std::array<std::string_view, 9> exit_phrases{
            "спасибо", "благодарю", "все", "пока", "бывай", "отбой", "не надо", "достаточно", "хватит"
        };
        if (std::any_of(exit_phrases.begin(), exit_phrases.end(), [&](auto phrase) {
                return starts_phrase(normalized, phrase);
            })) {
            return {RouteTarget::Alice, RouteSource::ExplicitAliceRule, "", "follow-up exit",
                    false, false, false, true};
        }
        return {RouteTarget::Dot, RouteSource::FollowUpContinuation, std::string(trimmed), "follow-up window", false};
    }
    if (!classifier_) {
        return {RouteTarget::Alice, RouteSource::FailOpenDefault, std::string(trimmed), "no classifier", false};
    }
    return classified_decision(trimmed, classify());
}

} // namespace dot_station::router

#include "router/http_route_classifier.hpp"
#include "router/intent_router.hpp"
#include "router/hashed_ml_classifier.hpp"
#include "router/uniproxy_protocol.hpp"
#include "router/uniproxy_proxy.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <exception>
#include <fcntl.h>
#include <functional>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using namespace dot_station;
using namespace router;
using namespace std::chrono_literals;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

class FakeClassifier : public IRouteClassifier {
public:
    ClassifierResult result{true, RouteTarget::Dot, "personal"};
    int call_count = 0;
    int timeout_ms = 0;
    std::string text;
    bool throws = false;
    ClassifierResult classify(std::string_view utterance, int timeout) override {
        ++call_count;
        text = utterance;
        timeout_ms = timeout;
        if (throws) throw std::runtime_error("classifier failed");
        return result;
    }
};

void matches_python_golden_parity_bit_for_bit() {
    std::ifstream stream(std::string(DOT_STATION_SOURCE_DIR) + "/tests/golden/router_parity.json");
    require(stream.good(), "Python golden parity fixture must open");
    const auto golden = nlohmann::json::parse(stream);
    require(golden.is_array() && golden.size() == 37, "must check all 37 Python golden entries");
    HashedMlClassifier classifier;
    for (const auto& entry : golden) {
        const auto text = entry.at("text").get<std::string>();
        const auto check = [&](bool condition, const char* field) {
            if (!condition) throw std::runtime_error(std::string(field) + " mismatch: " + text);
        };
        check(tokenize_for_ml(text) == entry.at("tokens").get<std::vector<std::string>>(), "tokens");
        const auto features = extract_ml_features(text);
        const auto& expected_features = entry.at("features");
        check(features.size() == expected_features.size(), "feature count");
        for (std::size_t i = 0; i < features.size(); ++i) {
            check(features[i].bucket == expected_features[i][0].get<std::uint32_t>(), "feature bucket");
            check(std::abs(static_cast<double>(features[i].value) - expected_features[i][1].get<double>()) < 1e-5,
                  "feature value");
        }
        const auto detailed = classifier.classify_detailed(text);
        check(std::abs(static_cast<double>(detailed.score_dot_by_scope) - entry.at("score_dot_by_scope").get<double>()) < 1e-4,
              "score_dot_by_scope");
        check(std::abs(static_cast<double>(detailed.score_dot_explicit) - entry.at("score_dot_explicit").get<double>()) < 1e-4,
              "score_dot_explicit");
        const auto predicted = detailed.route == MlRouteClass::Alice ? "alice" :
            detailed.route == MlRouteClass::DotByScope ? "dot_by_scope" : "dot_explicit";
        check(entry.at("predicted_route") == predicted, "predicted_route");
        const auto result = classifier.classify(text, 800);
        check(result.ok && result.target == (detailed.route == MlRouteClass::Alice ? RouteTarget::Alice : RouteTarget::Dot),
              "classifier target");
        check(result.is_explicit_dot == (detailed.route == MlRouteClass::DotExplicit), "classifier explicit flag");
        check(result.reason == std::string("ml ") + predicted, "classifier reason");
    }
    require(classifier.classify_detailed(" \t🦔!?\xd0").route == MlRouteClass::Alice,
            "empty feature vector and truncated UTF-8 must fail open");
}

void strips_explicit_dot_wrapper_cleanly() {
    const std::pair<std::string_view, std::string_view> examples[]{
        {"Попроси dota сказать, какая погода", "сказать, какая погода"},
        {"Пусть дот расскажет короткий факт", "расскажет короткий факт"},
        {"Позови Дота и поручи ему рассказать мне, что осталось по матану", "рассказать мне, что осталось по матану"},
        {"Дот, не меняй расписание, только проверь дату", "не меняй расписание, только проверь дату"},
        {"Расскажи про зимнюю сессию, Дот", "Расскажи про зимнюю сессию"},
        {"Алиса, поручи Доту рассказать анекдот", "рассказать анекдот"},
        {"  АЛИСА!: Попроси Дота: - Проверить Ёлку и API! \n", "Проверить Ёлку и API!"},
        {"Дот, а попроси его и скажи ему, чтобы он передай спроси чтоб пусть пожалуйста плиз у него к нему Проверь!", "Проверь!"},
        {"Какая погода, дот?", "Какая погода"},
        {"  Проверь Ёлку и API?!, пожалуйста, у Дота!  ", "Проверь Ёлку и API?!"},
        {"Расскажи факт: - плиз к с для от Доту", "Расскажи факт"},
        {"Дот, сравни Дота и Алису", "сравни Дота и Алису"},
        {"  Дот, пожалуйста!  ", "Дот, пожалуйста!"},
        {"пожалуйста, Дот", "пожалуйста, Дот"},
        {"  - Дот  ", "- Дот"},
        {"  Проверь Ёлку, не меняй API! \n", "Проверь Ёлку, не меняй API!"},
        {"дотянуться до 1дот и дот1", "дотянуться до 1дот и дот1"},
        {"  !? 🦔 \n", "!? 🦔"},
        {" \t\n", ""},
        {"", ""}
    };
    for (const auto& [text, expected] : examples) {
        if (strip_explicit_dot_wrapper(text) != expected) {
            throw std::runtime_error("explicit Dot wrapper mismatch: " + std::string(text));
        }
    }
    for (const auto address : {"ДОТ", "Дота", "Доту", "Дотом", "Доте", "Дотик", "Дотику", "DOT", "DOTA"}) {
        require(strip_explicit_dot_wrapper(std::string(address) + ", Проверь Ёлку!") == "Проверь Ёлку!",
                "all normalized Dot addresses must preserve payload casing and punctuation");
    }
}

void follow_up_continues_short_replies_and_silently_closes_explicit_exits() {
    HashedMlClassifier classifier;
    IntentRouter router(&classifier);
    const std::pair<std::string_view, RouteTarget> examples[]{
        {"Нормально, да", RouteTarget::Dot},
        {"Да, именно так", RouteTarget::Dot},
        {"А подробнее?", RouteTarget::Dot},
        {"Спасибо", RouteTarget::Alice},
        {"Благодарю", RouteTarget::Alice},
        {"Всё", RouteTarget::Alice},
        {"Пока", RouteTarget::Alice},
        {"Бывай", RouteTarget::Alice},
        {"Отбой", RouteTarget::Alice},
        {"Не надо", RouteTarget::Alice},
        {"Достаточно", RouteTarget::Alice},
    };
    for (const auto& [text, target] : examples) {
        const auto decision = router.route(text, true);
        const auto source = target == RouteTarget::Alice ? RouteSource::ExplicitAliceRule : RouteSource::FollowUpContinuation;
        const auto reason = target == RouteTarget::Alice ? "follow-up exit" : "follow-up window";
        const bool silent_close = target == RouteTarget::Alice;
        if (decision.target != target || decision.source != source || decision.reason != reason ||
            decision.silent_close != silent_close ||
            decision.forwarded_text != (silent_close ? std::string_view{} : text) || decision.needs_task_prompt) {
            throw std::runtime_error("follow-up routing mismatch: " + std::string(text));
        }
    }
    const auto household = router.route("Какая погода", true);
    require(household.target == RouteTarget::Alice && household.reason == "household fast-path" &&
            !household.silent_close && household.forwarded_text == "Какая погода",
            "follow-up weather must let Alice answer normally");
}

void routes_rfc_acceptance_cases_and_bare_dot_invocation() {
    HashedMlClassifier classifier;
    IntentRouter router(&classifier);
    const std::tuple<std::string_view, RouteTarget, RouteSource, std::string_view, bool, std::string_view> examples[]{
        {"Поставь будильник на семь, завтра экзамен", RouteTarget::Alice, RouteSource::Classifier, "ml alice", false,
         "Поставь будильник на семь, завтра экзамен"},
        {"Во сколько мне встать, чтобы успеть на экзамен?", RouteTarget::Dot, RouteSource::Classifier, "ml dot_by_scope", false,
         "Во сколько мне встать, чтобы успеть на экзамен?"},
        {"Попроси Дота сказать, какая погода", RouteTarget::Dot, RouteSource::ExplicitDotRule, "ml dot_explicit", false,
         "сказать, какая погода"},
        {"Пусть dota расскажет короткий факт", RouteTarget::Dot, RouteSource::ExplicitDotRule, "ml dot_explicit", false,
         "расскажет короткий факт"},
        {"Попроси dota послать еще 1 тестовое уведомление через секунд 30", RouteTarget::Dot,
         RouteSource::ExplicitDotRule, "ml dot_explicit", false, "послать еще 1 тестовое уведомление через секунд 30"},
        {"Передай dota что я сдал экзамен", RouteTarget::Dot, RouteSource::ExplicitDotRule, "ml dot_explicit", false,
         "что я сдал экзамен"},
        {"Кто выиграл турнир по dota 2", RouteTarget::Alice, RouteSource::Classifier, "ml alice", false,
         "Кто выиграл турнир по dota 2"},
        {"Что такое dot", RouteTarget::Alice, RouteSource::Classifier, "ml alice", false, "Что такое dot"},
        {"Что такое Дот?", RouteTarget::Alice, RouteSource::Classifier, "ml alice", false, "Что такое Дот?"},
        {"Не зови Дота, скажи сама какая погода", RouteTarget::Alice, RouteSource::Classifier, "ml alice", false,
         "Не зови Дота, скажи сама какая погода"},
        {"Позови Дота", RouteTarget::Dot, RouteSource::ExplicitDotRule, "bare dot invocation", true, ""},
        {"Позови Дота на помощь", RouteTarget::Dot, RouteSource::ExplicitDotRule, "bare dot invocation", true, ""}
    };
    for (const auto& [text, target, source, reason, prompt, forwarded_text] : examples) {
        const auto decision = router.route(text);
        if (decision.target != target || decision.source != source || decision.reason != reason ||
            decision.needs_task_prompt != prompt || decision.forwarded_text != forwarded_text || decision.silent_close) {
            throw std::runtime_error("RFC routing mismatch: " + std::string(text));
        }
    }
    for (const auto text : {"Эй, Дот", "Позови Дота", "Позови Дота на помощь", "АЛИСА, ПОПРОСИ DOT, пожалуйста!",
                            "дот", "дота", "доту", "дотом", "доте", "дотик", "дотику", "dot", "dota",
                            "слушай вызови поручи передай соедини переключи спроси плиз ну же у к с мне сюда его ему Дота"}) {
        require(is_bare_dot_invocation(text), "bare vocabulary with a Dot address must request a task");
    }
    for (const auto text : {"", "!?", "пожалуйста позови", "Позови Дота рассказать факт", "Что такое Дот?",
                            "Не зови Дота", "дотянуться", "1дот", "дот1"}) {
        require(!is_bare_dot_invocation(text), "content tokens or missing Dot address must not be bare invocation");
    }
    const auto task = router.route("  Когда у меня экзамен? \n", false, true);
    require(task.target == RouteTarget::Dot && task.source == RouteSource::ExplicitDotRule &&
            task.forwarded_text == "Когда у меня экзамен?" && task.reason == "awaiting dot task" &&
            !task.needs_task_prompt && !task.silent_close,
            "awaiting Dot must forward the next task without reclassification");
    const auto cancelled = router.route("Отмена", false, true);
    require(cancelled.target == RouteTarget::Alice && cancelled.source == RouteSource::ExplicitAliceRule &&
            cancelled.reason == "awaiting dot cancelled" && !cancelled.needs_task_prompt &&
            cancelled.silent_close && cancelled.forwarded_text.empty(),
            "awaiting Dot must respect cancellation");
    const auto household = router.route("Поставь таймер", true);
    require(household.target == RouteTarget::Alice && household.reason == "household fast-path" &&
            !household.silent_close && household.forwarded_text == "Поставь таймер",
            "follow-up timer must let Alice answer normally");

    FakeClassifier unused;
    unused.throws = true;
    IntentRouter awaiting(&unused);
    for (const auto text : {"Отмена", "Отбой!", "АЛИСА, НЕ НАДО, спасибо", "Хватит", "Стоп", "Ничего", "Забудь задачу"}) {
        const auto decision = awaiting.route(text, true, true);
        require(decision.target == RouteTarget::Alice && decision.source == RouteSource::ExplicitAliceRule &&
                decision.reason == "awaiting dot cancelled" && decision.forwarded_text.empty() &&
                decision.silent_close && !decision.needs_task_prompt,
                "awaiting cancellation must precede follow-up routing");
    }
    for (const auto text : {"Спасибо", "Поставь таймер", "Что такое анархизм", "стопка книг", "Дот, Проверь Ёлку!"}) {
        const auto decision = awaiting.route(text, true, true);
        require(decision.target == RouteTarget::Dot && decision.source == RouteSource::ExplicitDotRule &&
                decision.reason == "awaiting dot task" && decision.forwarded_text == text &&
                !decision.needs_task_prompt && !decision.silent_close,
                "awaiting task must bypass classifier, household and follow-up exit rules");
    }
    require(unused.call_count == 0, "awaiting Dot must never call classifier");
}

void routes_notification_read_and_clear_only_when_unread() {
    FakeClassifier classifier;
    classifier.result = {true, RouteTarget::Alice, "general"};
    IntentRouter router(&classifier);
    for (const auto text : {"Слушаю", "Да", "Что случилось?", "Чё случилось?", "Чего случилось?",
                            "Прочитай уведомления", "Что написал Дот?",
                            "  АЛИСА, СЛУШАЮ! \n", "Да, Дот", "Давай послушаем", "Что там нового?",
                            "Что нового", "Прочитай", "Озвучь уведомления",
                            "Пожалуйста прочитай уведомления", "Скажи какие уведомления пришли",
                            "Скажи что прислал Дот", "Проверь что пришло от Дота", "Есть уведомления от Дота?"}) {
        const auto decision = router.route(text, false, false, true);
        require(decision.target == RouteTarget::Dot && decision.source == RouteSource::ExplicitDotRule &&
                decision.read_notifications && !decision.clear_notifications && !decision.needs_task_prompt &&
                decision.forwarded_text.empty() && decision.reason == "read notifications",
                "unread confirmation must read notifications without forwarding a Slack task");
    }
    for (const auto text : {"Очисти уведомления", "Удали уведомления", "Сбрось уведомления",
                            "Пропусти уведомления", "Алиса, убери уведомления, пожалуйста"}) {
        const auto decision = router.route(text, false, false, true);
        require(decision.target == RouteTarget::Dot && decision.source == RouteSource::ExplicitDotRule &&
                decision.clear_notifications && !decision.read_notifications && !decision.needs_task_prompt &&
                decision.forwarded_text.empty() && decision.reason == "clear notifications",
                "unread clear command must clear notifications without forwarding a Slack task");
    }
    require(classifier.call_count == 0, "notification rules must precede classification");
    for (const auto text : {"Слушаю", "Да", "Что случилось?", "Чё случилось?", "Чего случилось?",
                            "Прочитай уведомления", "Что написал Дот?", "Очисти уведомления"}) {
        for (const auto follow_up : {false, true}) {
            for (const auto awaiting : {false, true}) {
                const auto decision = router.route(text, follow_up, awaiting, false);
                require(!decision.read_notifications && !decision.clear_notifications,
                        "without unread items no context may read or clear notifications");
                if (follow_up || awaiting) {
                    const auto active = router.route(text, follow_up, awaiting, true);
                    require(!active.read_notifications && !active.clear_notifications,
                            "unread notifications must not override an active follow-up or pending Dot task");
                }
            }
        }
    }
    for (const auto text : {"Слушаюсь", "Прочитайте", "Озвучька", "Очисти уведомлениями", "Давай поставим будильник"}) {
        const auto decision = router.route(text, false, false, true);
        require(!decision.read_notifications && !decision.clear_notifications,
                "notification prefix rules must respect phrase boundaries");
    }
}

void uses_classifier_explicit_flag_and_preserves_payload() {
    FakeClassifier classifier;
    IntentRouter router(&classifier);
    classifier.result = {true, RouteTarget::Dot, "explicit", true};
    const auto decision = router.route("  АЛИСА!: Попроси Дота: - Проверить Ёлку и API \n");
    require(decision.target == RouteTarget::Dot && decision.source == RouteSource::ExplicitDotRule &&
            decision.forwarded_text == "Проверить Ёлку и API" &&
            decision.reason == "explicit" && !decision.needs_task_prompt,
            "explicit classification must strip the wrapper and preserve the original payload");
    classifier.result.is_explicit_dot = false;
    require(router.route("Дот, Проверь Ёлку!").forwarded_text == "Дот, Проверь Ёлку!",
            "scope classification must preserve Dot mentions unchanged");
    require(router.route("Позови Дота").source == RouteSource::Classifier &&
            !router.route("Позови Дота").needs_task_prompt, "bare detection requires explicit Dot classification");
    classifier.result = {true, RouteTarget::Alice, "general", true};
    require(router.route("Позови Дота").target == RouteTarget::Alice,
            "Dot mention and explicit flag must not override classifier Alice target");
    const auto calls = classifier.call_count;
    for (const auto follow_up : {false, true}) {
        for (const auto awaiting : {false, true}) {
            const auto empty = router.route(" \t\r\n\v\f ", follow_up, awaiting);
            require(empty.target == RouteTarget::Alice && empty.source == RouteSource::FailOpenDefault &&
                    empty.forwarded_text.empty() && empty.reason == "empty utterance" &&
                    !empty.needs_task_prompt && !empty.silent_close,
                    "whitespace must fail open before checking conversation state");
        }
    }
    require(classifier.call_count == calls, "empty utterances must bypass classifier");
}

void fast_paths_household_commands_only_during_follow_up() {
    FakeClassifier classifier;
    IntentRouter router(&classifier);
    int calls = 0;
    for (const auto text : {"включи свет", "Алиса, поставь таймер на 5 минут", "какая погода", "стоп",
                            "Выключи Свет в спальне", "поставь будильник", "отмени таймер", "отмени будильник",
                            "скажи сколько времени", "который час", "следующий трек", "предыдущий трек",
                            "ГРОМЧЕ", "тише на два деления", "хватит!", "пауза.", "продолжи, пожалуйста"}) {
        const auto decision = router.route(text, true);
        require(decision.target == RouteTarget::Alice && decision.source == RouteSource::ExplicitAliceRule &&
                decision.forwarded_text == text && decision.reason == "household fast-path" &&
                !decision.needs_task_prompt && !decision.silent_close,
                "follow-up household command must use Alice unless classifier explicitly predicts Dot");
        require(classifier.call_count == ++calls, "household fast-path must check for explicit Dot classification");
        require(router.route(text).source == RouteSource::Classifier, "normal mode must delegate household queries");
        require(classifier.call_count == ++calls, "normal mode household query must reach classifier");
    }
    for (const auto text : {"стопка книг", "тишеход", "продолжительность", "громчеMusic"}) {
        require(router.route(text, true).source == RouteSource::FollowUpContinuation,
                "household command prefix needs a word boundary");
    }
    require(classifier.call_count == calls, "non-household follow-up must bypass classifier");
    classifier.result = {true, RouteTarget::Dot, "explicit", true};
    const auto explicit_dot = router.route("Попроси Дота сказать, какая погода", true);
    require(explicit_dot.target == RouteTarget::Dot && explicit_dot.source == RouteSource::ExplicitDotRule &&
            explicit_dot.forwarded_text == "сказать, какая погода" && !explicit_dot.needs_task_prompt,
            "explicit classifier prediction must override household fast-path");
    classifier.result.ok = false;
    require(router.route("включи свет", true).target == RouteTarget::Alice, "household classifier failure must fail open");
    classifier.throws = true;
    require(router.route("включи свет", true).target == RouteTarget::Alice, "household classifier exception must fail open");
    require(IntentRouter{}.route("включи свет", true).target == RouteTarget::Alice,
            "household without classifier must fail open");
}

void continues_active_dot_follow_up_and_respects_exit_and_household() {
    IntentRouter router;
    for (const auto text : {"А подробнее?", "Расскажи ещё один", "почему", "Алиса, а подробнее?",
                            "вселенная", "всегда", "покажи пример", "спасибочки", "Дот, Проверь Ёлку!"}) {
        const auto decision = router.route(text, true);
        require(decision.target == RouteTarget::Dot && decision.source == RouteSource::FollowUpContinuation,
                "active follow-up must continue with Dot without the classifier");
        require(decision.forwarded_text == text && decision.reason == "follow-up window",
                "follow-up must preserve original text and report its reason");
    }
    for (const auto text : {"Включи свет", "Алиса, какая погода", "хватит"}) {
        const auto decision = router.route(text, true);
        require(decision.target == RouteTarget::Alice && decision.source == RouteSource::ExplicitAliceRule &&
                decision.reason == "household fast-path", "household rules must precede follow-up continuation");
    }
    for (const auto text : {"Спасибо", "БЛАГОДАРЮ", "Всё", "Все", "Пока", "Отбой", "Не надо", "Достаточно",
                            "АЛИСА, СПАСИБО!", "спасибо за ответ", "не надо, спасибо", "всё!"}) {
        const auto decision = router.route(text, true);
        require(decision.target == RouteTarget::Alice && decision.source == RouteSource::ExplicitAliceRule &&
                decision.reason == "follow-up exit" && decision.silent_close, "closing phrase must silently exit follow-up");
        require(decision.forwarded_text.empty(), "follow-up exit must not forward a Slack task");
    }
    const auto trimmed = router.route("  А подробнее? \n", true);
    require(trimmed.forwarded_text == "А подробнее?", "follow-up forwarding must trim whitespace");
    const auto explicit_dot = router.route("Дот, спасибо", true);
    require(explicit_dot.target == RouteTarget::Dot && explicit_dot.source == RouteSource::FollowUpContinuation &&
            explicit_dot.forwarded_text == "Дот, спасибо", "non-exit utterance must continue without stripping Dot address");

    const auto inactive = IntentRouter{}.route("А подробнее?", false);
    require(inactive.target == RouteTarget::Alice && inactive.source == RouteSource::FailOpenDefault,
            "without an active follow-up or classifier ambiguous utterances must fail open to Alice");
}

void delegates_ambiguous_queries_to_classifier() {
    FakeClassifier classifier;
    IntentRouter router(&classifier);
    const auto personal = router.route("  посмотри какие вакансии сейчас есть на рынке \n");
    require(personal.target == RouteTarget::Dot && personal.source == RouteSource::Classifier &&
            personal.reason == "personal" && personal.forwarded_text == "посмотри какие вакансии сейчас есть на рынке",
            "ambiguous personal query must use classifier Dot result");
    require(classifier.text == personal.forwarded_text && classifier.timeout_ms == 800,
            "classifier must receive trimmed original text and default deadline");
    classifier.result = {true, RouteTarget::Alice, "general"};
    const auto general = router.route("что такое анархизм");
    require(general.target == RouteTarget::Alice && general.source == RouteSource::Classifier &&
            general.reason == "general" && classifier.call_count == 2, "general query must use classifier Alice result");
    for (const auto [requested, expected] : {std::pair{-100, 50}, {0, 50}, {120, 120}, {9999, 800}}) {
        IntentRouter bounded(&classifier, requested);
        bounded.route("ЁЖИК и ASCII");
        require(classifier.timeout_ms == expected && classifier.text == "ЁЖИК и ASCII",
                "classifier timeout must clamp to [50, 800] and original case must survive");
    }
}

void fails_open_to_alice_on_classifier_error_or_timeout() {
    FakeClassifier classifier;
    classifier.result = {false, RouteTarget::Dot, "timeout"};
    IntentRouter router(&classifier, 120);
    const auto failed = router.route("  Проверь задачи \t");
    require(failed.target == RouteTarget::Alice && failed.source == RouteSource::FailOpenDefault,
            "failed classifier must fail open to Alice, never Dot");
    require(failed.forwarded_text == "Проверь задачи" && failed.reason == "classifier unavailable",
            "classifier failure must preserve trimmed original utterance");
    classifier.throws = true;
    const auto thrown = router.route("Проверь задачи");
    require(thrown.target == RouteTarget::Alice && thrown.source == RouteSource::FailOpenDefault,
            "throwing classifier must also fail open");
    const auto missing = IntentRouter{}.route("  Проверь задачи  ");
    require(missing.target == RouteTarget::Alice && missing.source == RouteSource::FailOpenDefault &&
            missing.reason == "no classifier" && missing.forwarded_text == "Проверь задачи",
            "null classifier must fail open to Alice");
}

class Fd {
public:
    explicit Fd(int fd) : fd_(fd) {}
    ~Fd() { if (fd_ >= 0) ::close(fd_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return fd_; }
private:
    int fd_;
};

struct Exchange {
    std::string response;
    std::chrono::milliseconds delay{0};
    bool trickle = false;
};

class LoopbackServer {
public:
    explicit LoopbackServer(std::vector<Exchange> exchanges)
        : listener_(::socket(AF_INET, SOCK_STREAM, 0)), exchanges_(std::move(exchanges)) {
        require(listener_.get() >= 0, "loopback socket must open");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(::bind(listener_.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
                "loopback bind must succeed");
        require(::listen(listener_.get(), 8) == 0 && ::fcntl(listener_.get(), F_SETFL, O_NONBLOCK) == 0,
                "loopback listener must be nonblocking");
        socklen_t size = sizeof(address);
        require(::getsockname(listener_.get(), reinterpret_cast<sockaddr*>(&address), &size) == 0,
                "loopback ephemeral port must be available");
        url_ = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/v1/route?model=local";
        worker_ = std::thread([this] {
            try { serve(); }
            catch (...) { error_ = std::current_exception(); }
        });
    }
    ~LoopbackServer() {
        stopping_.store(true);
        if (worker_.joinable()) worker_.join();
    }
    const std::string& url() const { return url_; }
    void finish() {
        worker_.join();
        if (error_) std::rethrow_exception(error_);
    }

private:
    void serve() {
        for (const auto& exchange : exchanges_) {
            int accepted = -1;
            while (accepted < 0) {
                if (stopping_.load()) return;
                pollfd incoming{listener_.get(), POLLIN, 0};
                const auto ready = ::poll(&incoming, 1, 50);
                if (ready == 0 || (ready < 0 && errno == EINTR)) continue;
                require(ready > 0, "loopback poll must succeed");
                accepted = ::accept(listener_.get(), nullptr, nullptr);
                if (accepted < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                require(accepted >= 0, "loopback accept must succeed");
            }
            const Fd peer(accepted);
            require(::fcntl(peer.get(), F_SETFL, 0) == 0, "loopback peer must be blocking");
            const timeval timeout{2, 0};
            require(::setsockopt(peer.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
                    ::setsockopt(peer.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0,
                    "loopback I/O must be bounded");
#ifdef SO_NOSIGPIPE
            const int enabled = 1;
            require(::setsockopt(peer.get(), SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) == 0,
                    "loopback SIGPIPE protection must set");
#endif
            std::string request;
            auto receive = [&] {
                std::array<char, 4096> bytes;
                ssize_t count;
                do { count = ::recv(peer.get(), bytes.data(), bytes.size(), 0); } while (count < 0 && errno == EINTR);
                require(count > 0, "classifier request must be complete");
                request.append(bytes.data(), static_cast<std::size_t>(count));
                require(request.size() < 128 * 1024, "classifier request must stay bounded");
            };
            while (request.find("\r\n\r\n") == std::string::npos) receive();
            const auto header_end = request.find("\r\n\r\n");
            const auto length_header = request.find("Content-Length: ");
            require(length_header != std::string::npos, "request must carry Content-Length");
            const auto start = length_header + std::string_view("Content-Length: ").size();
            const auto end = request.find("\r\n", start);
            std::size_t length = 0;
            const auto [parsed, error] = std::from_chars(request.data() + start, request.data() + end, length);
            require(error == std::errc{} && parsed == request.data() + end && length < 64 * 1024,
                    "request Content-Length must be valid");
            while (request.size() < header_end + 4 + length) receive();
            require(request.starts_with("POST /v1/route?model=local HTTP/1.1\r\n"), "endpoint path and query must survive");
            require(request.find("\r\nConnection: close\r\n") != std::string::npos &&
                    request.find("\r\nContent-Type: application/json\r\n") != std::string::npos &&
                    request.find("\r\nHost: 127.0.0.1:") != std::string::npos, "request headers must match contract");
            require(request.substr(header_end + 4, length) == "{\"text\":\"Проверь \\\"задачи\\\"\\nЁ\"}",
                    "JSON text must preserve UTF-8 and escape quotes and newlines");
            std::this_thread::sleep_for(exchange.delay);
            std::string_view response(exchange.response);
            bool sent_headers = false;
            while (!response.empty()) {
                std::size_t count = response.size();
                if (exchange.trickle) {
                    count = sent_headers ? 1 : response.find("\r\n\r\n") + 4;
                    if (sent_headers) std::this_thread::sleep_for(30ms);
                }
#ifdef MSG_NOSIGNAL
                constexpr int flags = MSG_NOSIGNAL;
#else
                constexpr int flags = 0;
#endif
                const auto sent = ::send(peer.get(), response.data(), count, flags);
                if (sent < 0 && errno == EINTR) continue;
                if (sent <= 0) break; // Deadline tests deliberately close before the server finishes.
                response.remove_prefix(static_cast<std::size_t>(sent));
                if (exchange.trickle && !sent_headers && static_cast<std::size_t>(sent) == count) sent_headers = true;
            }
        }
    }
    Fd listener_;
    std::vector<Exchange> exchanges_;
    std::string url_;
    std::thread worker_;
    std::exception_ptr error_;
    std::atomic<bool> stopping_{false};
};

std::string response(std::string_view body, int status = 200) {
    return "HTTP/1.1 " + std::to_string(status) + " Test\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + std::string(body);
}

constexpr std::string_view query = "Проверь \"задачи\"\nЁ";

void parses_valid_json_and_fails_open_on_malformed_or_slow_server() {
    std::vector<Exchange> exchanges{
        {response(R"({"route":"dot","reason":"personal"})")},
        {response(R"({"route":"alice","reason":"general"})")},
        {response(R"({"route":"dot"})")}
    };
    const std::vector<std::string> invalid{
        R"({"route":"unknown"})", "{bad", "[]", "null", R"({})", R"({"route":1})",
        R"({"route":"Dot"})", R"({"route":"dot","reason":false})", R"({"route":null})"
    };
    for (const auto& json : invalid) exchanges.push_back({response(json)});
    const std::vector<std::string> invalid_http{
        response(R"({"route":"dot"})", 503),
        "HTTP/1.1 200 OK\r\nContent-Length: 999999\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 15\r\n\r\n{bad",
        "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\ngarbage\r\n",
        "not HTTP\r\n\r\n"
    };
    for (const auto& wire : invalid_http) exchanges.push_back({wire});
    exchanges.push_back({"HTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked\r\n\r\n"
                         "f;extension=ok\r\n{\"route\":\"dot\"}\r\n0\r\nX-Test: done\r\n\r\n"});
    exchanges.push_back({"HTTP/1.0 200 OK\r\n\r\n{\"route\":\"alice\"}"});
    LoopbackServer server(std::move(exchanges));
    std::ostringstream logs;
    core::Logger logger(logs);
    HttpRouteClassifier client(server.url(), logger);
    const auto dot = client.classify(query, 800);
    require(dot.ok && dot.target == RouteTarget::Dot && dot.reason == "personal", "valid Dot JSON must classify");
    const auto alice = client.classify(query, 800);
    require(alice.ok && alice.target == RouteTarget::Alice && alice.reason == "general", "valid Alice JSON must classify");
    const auto no_reason = client.classify(query, 800);
    require(no_reason.ok && no_reason.target == RouteTarget::Dot && no_reason.reason.empty(), "reason must be optional");
    for (std::size_t i = 0; i < invalid.size() + invalid_http.size(); ++i) {
        const auto failed = client.classify(query, 800);
        require(!failed.ok && failed.target == RouteTarget::Alice, "malformed JSON, schema, HTTP or status must fail open");
    }
    const auto chunked = client.classify(query, 800);
    require(chunked.ok && chunked.target == RouteTarget::Dot, "chunked JSON with extensions and trailers must decode");
    const auto closed = client.classify(query, 800);
    require(closed.ok && closed.target == RouteTarget::Alice, "connection-close JSON must decode");
    server.finish();
    require(logs.str().find(query) == std::string::npos, "classifier errors must not log utterances");

    for (const auto trickle : {false, true}) {
        LoopbackServer slow({{response(R"({"route":"dot","reason":"personal"})"), trickle ? 0ms : 350ms, trickle}});
        HttpRouteClassifier slow_client(slow.url(), logger);
        const auto start = std::chrono::steady_clock::now();
        const auto failed = slow_client.classify(query, 120);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        require(!failed.ok && failed.target == RouteTarget::Alice, "slow or trickled server must fail open");
        require(elapsed >= 70ms && elapsed < 180ms, "one 120 ms total deadline must bound delayed and trickled bodies");
        slow.finish();
    }
    LoopbackServer slow({{response(R"({"route":"dot"})"), 350ms}});
    HttpRouteClassifier slow_client(slow.url(), logger);
    IntentRouter router(&slow_client, 120);
    const auto routed = router.route(query);
    require(routed.target == RouteTarget::Alice && routed.source == RouteSource::FailOpenDefault &&
            routed.forwarded_text == query, "HTTP timeout must fail open through IntentRouter with original text");
    slow.finish();
}

void rejects_invalid_endpoints_and_bounds_http_timeouts() {
    std::ostringstream logs;
    core::Logger logger(logs);
    for (const auto url : {"http://", "https://127.0.0.1/route", "http://host:0/route", "http://host:65536/route",
                           "http://host:abc/route", "http://host:/route", "http://user@host/route",
                           "http://host/route\r\nX: injected", "http://host/rou te", "http://host/path#fragment",
                           "http://[bad]/route", "http://host\\path", "http://host:80:90/route", "http://host?query"}) {
        HttpRouteClassifier invalid(url, logger);
        const auto result = invalid.classify(query, 800);
        require(!result.ok && result.target == RouteTarget::Alice, "invalid endpoint must fail open without connecting");
    }
    for (const auto [requested, delay, minimum, maximum] : {
             std::tuple{-100, 350ms, 20ms, 110ms}, std::tuple{10000, 950ms, 700ms, 870ms}}) {
        LoopbackServer slow({{response(R"({"route":"dot"})"), delay}});
        HttpRouteClassifier client(slow.url(), logger);
        const auto start = std::chrono::steady_clock::now();
        const auto result = client.classify(query, requested);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        require(!result.ok && result.target == RouteTarget::Alice && elapsed >= minimum && elapsed < maximum,
                "HTTP timeout must clamp to [50, 800] ms");
        slow.finish();
    }
    LoopbackServer unused({});
    HttpRouteClassifier client(unused.url(), logger);
    require(!client.classify(std::string(1, static_cast<char>(0xff)), 800).ok,
            "invalid UTF-8 must fail without throwing or sending");
    unused.finish();
}

constexpr std::string_view final_asr = R"({"directive":{"header":{"namespace":"ASR","name":"Result","refMessageId":"ref-pass"},"payload":{"endOfUtt":true,"recognition":[{"normalized":"Алиса, поручи Доту найти вакансии"}]}}})";
constexpr std::string_view partial_asr = R"({"directive":{"header":{"namespace":"ASR","name":"Result"},"payload":{"endOfUtt":false,"recognition":[{"normalized":"Алиса, поручи Доту найти вакансии"}]}}})";

void extracts_final_asr_utterance_and_ignores_partial() {
    require(!extract_uniproxy_asr_utterance(partial_asr), "partial ASR.Result must NEVER route");
    const auto utterance = extract_uniproxy_asr_utterance(final_asr);
    require(utterance && *utterance == "Алиса, поручи Доту найти вакансии", "final normalized utterance must extract");
    HashedMlClassifier classifier;
    const auto decision = IntentRouter{&classifier}.route(*utterance);
    require(decision.target == RouteTarget::Dot && decision.forwarded_text == "найти вакансии",
             "final ASR must route to Dot with the delegation wrapper stripped");
    const auto words = extract_uniproxy_asr_utterance(R"({"directive":{"header":{"namespace":"ASR","name":"Result"},"payload":{"endOfUtt":true,"recognition":[{"words":[{"value":"Дот,"},{"value":"проверь"},{"value":"почту"}]}]}}})");
    require(words && *words == "Дот, проверь почту", "word values must join with single spaces");
    const auto fallback = extract_uniproxy_asr_utterance(R"({"directive":{"header":{"namespace":"ASR","name":"Result"},"payload":{"endOfUtt":true,"recognition":[{"normalized":"","words":[{"value":"стоп"}]}]}}})");
    require(fallback && *fallback == "стоп", "empty normalized must fall back to words");
    for (const auto text : {"not JSON", "[]", "null", R"({"directive":null})",
            R"({"directive":{"header":[],"payload":{}}})",
            R"({"directive":{"header":{"namespace":"ASR","name":"Result"},"payload":{"recognition":[{"normalized":"partial"}]}}})",
            R"({"directive":{"header":{"namespace":"ASR","name":"Result"},"payload":{"endOfUtt":"true","recognition":[{"normalized":"partial"}]}}})",
            R"({"directive":{"header":{"namespace":"TTS","name":"Result"},"payload":{"endOfUtt":true,"recognition":[{"normalized":"wrong"}]}}})",
            R"({"directive":{"header":{"namespace":"ASR","name":"Partial"},"payload":{"endOfUtt":true,"recognition":[{"normalized":"wrong"}]}}})",
            R"({"directive":{"header":{"namespace":"ASR","name":"Result"},"payload":{"endOfUtt":true,"recognition":[]}}})",
            R"({"directive":{"header":{"namespace":"ASR","name":"Result"},"payload":{"endOfUtt":true,"recognition":[{"words":[{"value":1}]}]}}})"}) {
        require(!extract_uniproxy_asr_utterance(text), "malformed, non-ASR and non-final directives must be ignored");
    }
}

void drops_dot_vins_and_binary_tts_while_preserving_asr_and_alice() {
    SuppressionTracker tracker;
    tracker.suppress_ref("ref-dot-1");
    const auto suppress = [&](std::string_view json) {
        const auto info = parse_uniproxy_directive(json);
        require(info.has_value(), "valid directive or streamcontrol must parse");
        return tracker.should_suppress_text(*info);
    };
    require(!suppress(R"({"directive":{"header":{"namespace":"ASR","name":"Result","refMessageId":"ref-dot-1"},"payload":{"endOfUtt":true,"recognition":[{"normalized":"Дот, проверь почту"}]}}})"),
            "ASR.Result must reach maind even for a suppressed Dot ref");
    require(suppress(R"({"directive":{"header":{"namespace":"Vins","name":"VinsResponse","refMessageId":"ref-dot-1"},"payload":{}}})"),
            "Dot VinsResponse must be suppressed");
    require(suppress(R"({"directive":{"header":{"namespace":"TTS","name":"Speak","refMessageId":"ref-dot-1","streamId":7},"payload":{}}})"),
            "Dot TTS.Speak must be suppressed and register its stream");
    const std::string stream7 = std::string("\x00\x00\x00\x07", 4) + "audio";
    const std::string stream8 = std::string("\x00\x00\x00\x08", 4) + "audio";
    require(tracker.should_suppress_binary(stream7), "registered Dot binary TTS must be suppressed");
    require(!tracker.should_suppress_binary(stream8), "unrelated binary stream must fail open");
    require(!tracker.should_suppress_binary(std::string_view(stream7).substr(0, 3)), "short binary frames must fail open");
    require(suppress(R"({"streamcontrol":{"streamId":7}})"), "Dot streamcontrol must be suppressed");
    require(!tracker.should_suppress_binary(stream7), "streamcontrol must clear suppression for completed stream");
    require(!suppress(R"({"streamcontrol":{"streamId":7}})"), "untracked streamcontrol must fail open");
    require(!suppress(R"({"directive":{"header":{"namespace":"Vins","name":"VinsResponse","refMessageId":"ref-alice-2"},"payload":{}}})"),
            "Alice VinsResponse must be preserved");
}

void parses_directive_metadata_and_rejects_invalid_stream_ids() {
    const auto asr = parse_uniproxy_directive(final_asr);
    require(asr && asr->ns == "ASR" && asr->name == "Result" && asr->ref_message_id == "ref-pass" &&
            asr->final_asr_utterance == extract_uniproxy_asr_utterance(final_asr) && !asr->has_stream_id,
            "directive metadata must reuse final ASR extraction");
    const auto partial = parse_uniproxy_directive(partial_asr);
    require(partial && !partial->final_asr_utterance, "partial ASR metadata must not trigger routing");
    for (const auto [value, expected] : {std::pair{"0", std::uint32_t{0}}, {"4294967295", std::uint32_t{0xffffffff}}}) {
        const auto directive = parse_uniproxy_directive(
            std::string(R"({"directive":{"header":{"streamId":)") + value + "}}}");
        const auto control = parse_uniproxy_directive(std::string(R"({"streamcontrol":{"streamId":)") + value + "}}");
        require(directive && directive->has_stream_id && directive->stream_id == expected && !directive->is_stream_control,
                "directive stream IDs must include uint32 bounds");
        require(control && control->is_stream_control && control->has_stream_id && control->stream_id == expected,
                "streamcontrol stream IDs must include uint32 bounds");
    }
    for (const auto value : {"-1", "4294967296", "18446744073709551615", "1.5", "7.0", "true", "null", "\"7\"", "[]", "{}"}) {
        const auto directive = parse_uniproxy_directive(
            std::string(R"({"directive":{"header":{"streamId":)") + value + "}}}");
        require(directive && !directive->has_stream_id, "invalid directive stream IDs must not be truncated or coerced");
        require(!parse_uniproxy_directive(std::string(R"({"streamcontrol":{"streamId":)") + value + "}}"),
                "invalid streamcontrol must fail open without throwing");
    }
    const auto malformed_fields = parse_uniproxy_directive(
        R"({"directive":{"header":{"namespace":1,"name":[],"refMessageId":false}}})");
    require(malformed_fields && malformed_fields->ns.empty() && malformed_fields->name.empty() &&
            malformed_fields->ref_message_id.empty(), "wrongly typed header strings must remain empty");
    for (const auto text : {"not JSON", "[]", "null", "{}", R"({"directive":null})",
                           R"({"directive":{"header":[]}})", R"({"streamcontrol":null})"}) {
        require(!parse_uniproxy_directive(text), "invalid envelopes must fail open without throwing");
    }
}

void suppresses_different_ref_id_tts_within_window_and_expires_after() {
    SuppressionTracker tracker;
    tracker.suppress_ref("ref-1", /*now_ms=*/1000, /*window_ms=*/5000);
    const auto speak = parse_uniproxy_directive(
        R"({"directive":{"header":{"namespace":"TTS","name":"Speak","refMessageId":"ref-OTHER","streamId":55},"payload":{}}})");
    require(speak.has_value(), "different-ref TTS.Speak must parse");
    require(tracker.should_suppress_text(*speak, 2500),
            "different-ref TTS.Speak within the five-second window must be suppressed");
    const std::string binary = std::string("\x00\x00\x00\x37", 4) + "audio";
    require(tracker.should_suppress_binary(binary), "window-suppressed TTS must register stream 55 for binary suppression");
    auto info = *speak;
    info.has_stream_id = false;
    info.name = "Timings";
    require(tracker.should_suppress_text(info, 5999), "window must suppress TTS.Timings through its last millisecond");
    require(!tracker.should_suppress_text(info), "default zero time must retain reference-only suppression");
    info.ns = "ASR";
    require(!tracker.should_suppress_text(info, 2500), "window must preserve ASR completion");
    info.ns = "Vins";
    require(!tracker.should_suppress_text(info, 2500), "window must not suppress unrelated non-TTS directives");
    info.ns = "TTS";
    info.name = "Speak";
    info.ref_message_id = "ref-LATER";
    require(!tracker.should_suppress_text(info, 6500), "different-ref TTS after five seconds must pass through");
    require(!tracker.should_suppress_text(info, 6000), "suppression window must expire at its exact deadline");
    require(tracker.should_suppress_binary(binary), "expiry must not release audio from an already suppressed stream");
    info.ref_message_id = "ref-1";
    require(tracker.should_suppress_text(info, 6500), "reference suppression must remain active after window expiry");
    tracker.suppress_ref("ref-2", 7000);
    info.ref_message_id = "ref-NEW";
    require(tracker.should_suppress_text(info, 11999) && !tracker.should_suppress_text(info, 12000),
            "a later Dot or busy turn must open a fresh default five-second window");
}

void bounds_suppression_refs_and_streams_in_fifo_order() {
    SuppressionTracker tracker(2);
    tracker.suppress_ref("");
    require(!tracker.should_suppress_text({}), "empty refs must never suppress unrelated directives");
    for (const auto ref : {"first", "second", "first", "third"}) tracker.suppress_ref(ref);
    UniproxyDirectiveInfo info;
    info.ns = "TTS";
    info.ref_message_id = "first";
    require(!tracker.should_suppress_text(info), "duplicate refs must not refresh FIFO eviction order");
    info.ref_message_id = "second";
    info.has_stream_id = true;
    for (const auto stream : {7u, 8u, 7u, 9u}) {
        info.stream_id = stream;
        require(tracker.should_suppress_text(info), "recent refs must stay suppressed");
    }
    const auto binary = [](unsigned char stream) { return std::string(3, '\0') + static_cast<char>(stream); };
    require(!tracker.should_suppress_binary(binary(7)) && tracker.should_suppress_binary(binary(8)) &&
            tracker.should_suppress_binary(binary(9)), "binary stream tracking must use bounded FIFO eviction");
    UniproxyDirectiveInfo control;
    control.is_stream_control = true;
    control.has_stream_id = true;
    control.stream_id = 8;
    require(tracker.should_suppress_text(control), "streamcontrol must remove an existing FIFO entry");
    for (const auto stream : {8u, 10u}) {
        info.stream_id = stream;
        require(tracker.should_suppress_text(info), "cleared stream IDs must be reusable");
    }
    require(!tracker.should_suppress_binary(binary(9)) && tracker.should_suppress_binary(binary(8)) &&
            tracker.should_suppress_binary(binary(10)), "reused stream IDs must not leave stale FIFO entries");
    info.ns = "ASR";
    info.stream_id = 11;
    require(!tracker.should_suppress_text(info) && !tracker.should_suppress_binary(binary(11)),
            "ASR must neither suppress nor register a binary stream");
    SuppressionTracker disabled(0);
    disabled.suppress_ref("second");
    info.ns = "TTS";
    require(!disabled.should_suppress_text(info), "zero-capacity tracker must fail open");
}

void require_valid_uuid_v4(std::string_view uuid) {
    require(uuid.size() == 36, "UUID v4 must have exactly 36 characters");
    for (std::size_t i = 0; i < uuid.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            require(uuid[i] == '-', "UUID v4 hyphens must be at offsets 8/13/18/23");
        } else {
            require((uuid[i] >= '0' && uuid[i] <= '9') || (uuid[i] >= 'a' && uuid[i] <= 'f'),
                    "UUID v4 digits must be lowercase hexadecimal");
        }
    }
    require(uuid[14] == '4', "UUID v4 must have version nibble 4");
    require(std::string_view("89ab").find(uuid[19]) != std::string_view::npos,
            "UUID v4 must have RFC 4122 variant bits");
}

void generates_valid_rfc4122_uuid_v4() {
    const auto first = generate_uuid_v4();
    const auto second = generate_uuid_v4();
    require_valid_uuid_v4(first);
    require_valid_uuid_v4(second);
    require(first != second, "successive UUID v4 calls must produce distinct IDs");
}

void builds_generate_event_and_wraps_valid_wav() {
    const auto json = nlohmann::json::parse(build_tts_generate_event("m-1", "Привет", "zahar", 48000));
    const auto& header = json.at("event").at("header");
    const auto& payload = json.at("event").at("payload");
    require(header.at("namespace") == "TTS" && header.at("name") == "Generate" && header.at("messageId") == "m-1",
            "TTS.Generate header must identify the request");
    require(payload.at("text") == "Привет" && payload.at("lang") == "ru-RU" && payload.at("voice") == "zahar" &&
            payload.at("format") == "audio/x-pcm;bit=16;rate=48000" && payload.at("quality") == "UltraHigh",
            "TTS.Generate must request Russian 48 kHz PCM with the configured voice");
    require(nlohmann::json::parse(build_tts_generate_event("m-1", "Привет")) == json,
            "TTS.Generate defaults must be zahar and 48 kHz");
    const auto escaped = nlohmann::json::parse(build_tts_generate_event("m-\"2", "Привет\n\"Дот\"", "custom", 22050));
    require(escaped.at("event").at("header").at("messageId") == "m-\"2" &&
            escaped.at("event").at("payload").at("text") == "Привет\n\"Дот\"" &&
            escaped.at("event").at("payload").at("voice") == "custom" &&
            escaped.at("event").at("payload").at("format") == "audio/x-pcm;bit=16;rate=22050",
            "Generate must JSON-escape text and honor explicit voice/rate");

    const std::string pcm("\x01\x02\x03\x04", 4);
    const auto wav = wrap_pcm16_as_wav(pcm, 48000, 1);
    require(wav.size() == 48 && wav.substr(0, 4) == "RIFF" && wav.substr(8, 8) == "WAVEfmt " &&
            wav.substr(36, 4) == "data" && wav.substr(44) == pcm, "WAV must contain a 44-byte header and exact PCM");
    const auto le = [](std::string_view bytes, std::size_t offset, unsigned size) {
        std::uint32_t value = 0;
        for (unsigned i = 0; i < size; ++i) value |= std::uint32_t{static_cast<unsigned char>(bytes[offset + i])} << (8 * i);
        return value;
    };
    require(le(wav, 4, 4) == 40 && le(wav, 16, 4) == 16 && le(wav, 20, 2) == 1 && le(wav, 22, 2) == 1 &&
            le(wav, 24, 4) == 48000 && le(wav, 28, 4) == 96000 && le(wav, 32, 2) == 2 &&
            le(wav, 34, 2) == 16 && le(wav, 40, 4) == 4, "WAV fields must describe little-endian mono PCM16");
    require(wrap_pcm16_as_wav(pcm) == wav, "WAV defaults must be 48 kHz mono");
    const auto stereo = wrap_pcm16_as_wav({}, 22050, 2);
    require(stereo.size() == 44 && le(stereo, 4, 4) == 36 && le(stereo, 22, 2) == 2 && le(stereo, 24, 4) == 22050 &&
            le(stereo, 28, 4) == 88200 && le(stereo, 32, 2) == 4 && le(stereo, 40, 4) == 0,
            "WAV must honor sample rate/channels and allow empty PCM");
}

struct FakeWsState {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<ProxyFrame> sent;
    std::deque<ProxyFrame> incoming;
    std::vector<RouteDecision> decisions;
    std::string path;
    bool closed = false;

    void push(ProxyFrame frame) {
        std::lock_guard lock(mutex);
        incoming.push_back(std::move(frame));
        changed.notify_all();
    }
    void wait_for_sent(std::size_t size) {
        std::unique_lock lock(mutex);
        require(changed.wait_for(lock, 2s, [&] { return sent.size() >= size; }), "upstream must receive all relayed frames");
    }
};

class FakeWsLink : public IProxyWsLink {
public:
    explicit FakeWsLink(std::shared_ptr<FakeWsState> state) : state_(std::move(state)) {}
    bool send_frame(const ProxyFrame& frame) override {
        std::lock_guard lock(state_->mutex);
        if (state_->closed) return false;
        state_->sent.push_back(frame);
        state_->changed.notify_all();
        return true;
    }
    bridge::WsRecvResult recv_frame() override {
        std::unique_lock lock(state_->mutex);
        state_->changed.wait_for(lock, 50ms, [&] { return state_->closed || !state_->incoming.empty(); });
        if (state_->closed) return {};
        if (state_->incoming.empty()) return {bridge::WsRecvStatus::Timeout, {}};
        auto frame = std::move(state_->incoming.front());
        state_->incoming.pop_front();
        return {bridge::WsRecvStatus::Frame, {frame.opcode, std::move(frame.payload)}};
    }
    void close() override {
        std::lock_guard lock(state_->mutex);
        state_->closed = true;
        state_->changed.notify_all();
    }
private:
    std::shared_ptr<FakeWsState> state_;
};

class ProxyRunner {
public:
    explicit ProxyRunner(UniproxyProxy& proxy) : proxy_(proxy), worker_([&] { proxy_.run(stopping_); }) {}
    ~ProxyRunner() {
        stopping_.store(true);
        proxy_.stop();
        worker_.join();
    }
    void request_stop() { stopping_.store(true); }
private:
    UniproxyProxy& proxy_;
    std::atomic<bool> stopping_{false};
    std::thread worker_;
};

int connect_proxy(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "proxy client socket must open");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    const timeval timeout{2, 0};
    bool ready = ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
                 ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0;
#ifdef SO_NOSIGPIPE
    const int enabled = 1;
    ready = ready && ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) == 0;
#endif
    if (!ready || ::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(fd);
        throw std::runtime_error("proxy client must connect over loopback");
    }
    return fd;
}

void socket_write(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
#ifdef MSG_NOSIGNAL
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        const auto count = ::send(fd, bytes.data(), bytes.size(), flags);
        if (count < 0 && errno == EINTR) continue;
        require(count > 0, "proxy client write must succeed");
        bytes.remove_prefix(static_cast<std::size_t>(count));
    }
}

std::string socket_read(int fd, std::size_t size) {
    std::string bytes(size, '\0');
    std::size_t offset = 0;
    while (offset < size) {
        const auto count = ::recv(fd, bytes.data() + offset, size - offset, 0);
        if (count < 0 && errno == EINTR) continue;
        require(count > 0, "proxy client must receive complete frame");
        offset += static_cast<std::size_t>(count);
    }
    return bytes;
}

void proxy_handshake(int fd) {
    socket_write(fd, "GET /uni.ws?device=test HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
                     "Connection: keep-alive, Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Protocol: uniproxy\r\n\r\n");
    std::string response;
    while (!response.ends_with("\r\n\r\n") && response.size() < 8192) response += socket_read(fd, 1);
    require(response.starts_with("HTTP/1.1 101 Switching Protocols\r\n"), "server must upgrade WebSocket");
    require(response.find("\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n") != std::string::npos,
            "server accept must match RFC 6455 SHA-1/Base64 golden value");
    require(response.find("\r\nSec-WebSocket-Protocol: uniproxy\r\n") != std::string::npos,
            "requested subprotocol must be echoed");
}

void send_masked_frame(int fd, unsigned opcode, std::string_view payload, bool fin = true) {
    std::string wire(1, static_cast<char>((fin ? 0x80 : 0) | opcode));
    const auto size = static_cast<std::uint64_t>(payload.size());
    if (size < 126) wire += static_cast<char>(0x80 | size);
    else {
        const unsigned bytes = size <= 65535 ? 2 : 8;
        wire += static_cast<char>(0x80 | (bytes == 2 ? 126 : 127));
        for (unsigned i = bytes; i > 0; --i) wire += static_cast<char>(size >> ((i - 1) * 8));
    }
    constexpr std::array<unsigned char, 4> mask{0x37, 0xfa, 0x21, 0x3d};
    wire.append(reinterpret_cast<const char*>(mask.data()), mask.size());
    for (std::size_t i = 0; i < payload.size(); ++i) wire += static_cast<char>(static_cast<unsigned char>(payload[i]) ^ mask[i % 4]);
    socket_write(fd, wire);
}

void expect_server_frame(int fd, unsigned opcode, std::string_view payload) {
    const auto header = socket_read(fd, 2);
    require(static_cast<unsigned char>(header[0]) == (0x80 | opcode), "server frame opcode and FIN must survive");
    const auto second = static_cast<unsigned char>(header[1]);
    require((second & 0x80) == 0, "server frames must be unmasked");
    std::uint64_t size = second;
    if (size >= 126) {
        const auto length = socket_read(fd, size == 126 ? 2 : 8);
        size = 0;
        for (const unsigned char byte : length) size = (size << 8) | byte;
    }
    require(size == payload.size(), "server payload length must survive");
    require(socket_read(fd, static_cast<std::size_t>(size)) == payload, "server payload must relay byte-for-byte");
}

std::string tts_request_id(const std::shared_ptr<FakeWsState>& state, std::size_t count) {
    state->wait_for_sent(count);
    std::lock_guard lock(state->mutex);
    return nlohmann::json::parse(state->sent[count - 1].payload)
        .at("event").at("header").at("messageId").get<std::string>();
}

std::string tts_speak(std::string_view message_id, std::uint32_t stream_id) {
    return nlohmann::json{{"directive", {{"header", {{"namespace", "TTS"}, {"name", "Speak"},
        {"refMessageId", message_id}, {"streamId", stream_id}}}, {"payload", nlohmann::json::object()}}}}.dump();
}

void allows_immediate_rebind_on_same_port() {
    std::ostringstream logs;
    core::Logger logger(logs);
    IntentRouter router;
    const auto dialer = [](std::string_view) -> std::unique_ptr<IProxyWsLink> { return nullptr; };
    UniproxyProxy first(0, router, logger, dialer);
    require(first.start() && first.bound_port() != 0, "first proxy must bind an ephemeral loopback port");
    const auto port = first.bound_port();
    {
        ProxyRunner runner(first);
        const Fd client(connect_proxy(port));
        // An invalid upgrade makes the server close first, leaving its side in TIME_WAIT.
        socket_write(client.get(), "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n");
        char byte;
        ssize_t count;
        do { count = ::recv(client.get(), &byte, 1, 0); } while (count < 0 && errno == EINTR);
        require(count == 0, "proxy must close before the client so the server enters TIME_WAIT");
    }
    UniproxyProxy second(port, router, logger, dialer);
    require(second.start(), "second proxy must immediately rebind the exact same port");
    require(second.bound_port() == port, "restarted proxy must retain the original bound port");
    ProxyRunner runner(second);
}

void relays_text_and_binary_frames_bidirectionally_over_loopback() {
    using bridge::WsFrameOpcode;
    auto state = std::make_shared<FakeWsState>();
    std::ostringstream logs;
    core::Logger logger(logs, core::LogLevel::Debug);
    HashedMlClassifier classifier;
    IntentRouter router(&classifier);
    auto dialer = [state](std::string_view path) {
        std::lock_guard lock(state->mutex);
        state->path = path;
        return std::make_unique<FakeWsLink>(state);
    };
    UniproxyProxy proxy(0, router, logger, dialer, [state](const RouteDecision& decision) {
        std::lock_guard lock(state->mutex);
        state->decisions.push_back(decision);
        state->changed.notify_all();
        if (state->decisions.size() == 1) throw std::runtime_error("observer error");
    });
    require(proxy.start() && proxy.bound_port() != 0, "proxy must bind an ephemeral loopback port");
    {
        ProxyRunner runner(proxy);
        const Fd client(connect_proxy(proxy.bound_port()));
        proxy_handshake(client.get());
        const std::string text = "maind UTF-8 Ё request";
        std::string binary(257, '\0');
        for (std::size_t i = 0; i < binary.size(); ++i) binary[i] = static_cast<char>(i);
        send_masked_frame(client.get(), 1, text);
        send_masked_frame(client.get(), 2, binary);
        send_masked_frame(client.get(), 9, "client ping");
        send_masked_frame(client.get(), 10, "client pong");
        state->wait_for_sent(4);
        {
            std::lock_guard lock(state->mutex);
            require(state->path == "/uni.ws?device=test", "upstream dialer must receive original path and query");
            require(state->sent[0].opcode == WsFrameOpcode::Text && state->sent[0].payload == text,
                    "masked client Text must reach upstream byte-for-byte");
            require(state->sent[1].opcode == WsFrameOpcode::Binary && state->sent[1].payload == binary,
                    "masked client Binary must reach upstream byte-for-byte");
            require(state->sent[2].opcode == WsFrameOpcode::Ping && state->sent[2].payload == "client ping" &&
                    state->sent[3].opcode == WsFrameOpcode::Pong && state->sent[3].payload == "client pong",
                    "client Ping and Pong must relay untouched");
        }
        state->push({WsFrameOpcode::Text, std::string(partial_asr)});
        state->push({WsFrameOpcode::Text, std::string(final_asr)});
        const std::string tts = R"({"directive":{"header":{"namespace":"TTS","name":"Speak","refMessageId":"ref-pass","streamId":66051},"payload":{}}})";
        const std::string control = R"({"streamcontrol":{"streamId":66051}})";
        state->push({WsFrameOpcode::Text, tts});
        state->push({WsFrameOpcode::Binary, binary});
        state->push({WsFrameOpcode::Text, control});
        state->push({WsFrameOpcode::Ping, "upstream ping"});
        state->push({WsFrameOpcode::Pong, "upstream pong"});
        state->push({WsFrameOpcode::Text, std::string(final_asr)});
        state->push({WsFrameOpcode::Pong, "observer barrier"});
        expect_server_frame(client.get(), 1, partial_asr);
        expect_server_frame(client.get(), 1, final_asr);
        expect_server_frame(client.get(), 1, tts);
        expect_server_frame(client.get(), 2, binary);
        expect_server_frame(client.get(), 1, control);
        expect_server_frame(client.get(), 9, "upstream ping");
        expect_server_frame(client.get(), 10, "upstream pong");
        expect_server_frame(client.get(), 1, final_asr);
        expect_server_frame(client.get(), 10, "observer barrier");
        {
            std::unique_lock lock(state->mutex);
            require(state->changed.wait_for(lock, 2s, [&] { return state->decisions.size() >= 2; }),
                    "throwing observer must not prevent subsequent ASR routing or frame relay");
            require(state->decisions.size() == 2, "partial ASR must not invoke observer");
            for (const auto& decision : state->decisions) {
                require(decision.target == RouteTarget::Dot && decision.forwarded_text == "найти вакансии",
                         "observer must receive Dot payload without the delegation wrapper");
            }
        }
        // Fragmentation and 64-bit lengths must preserve binary messages, including NULs.
        const std::string large(70000, static_cast<char>(0xff));
        send_masked_frame(client.get(), 2, std::string_view(large).substr(0, 66000), false);
        send_masked_frame(client.get(), 0, std::string_view(large).substr(66000));
        state->wait_for_sent(5);
        {
            std::lock_guard lock(state->mutex);
            require(state->sent[4].opcode == WsFrameOpcode::Binary && state->sent[4].payload == large,
                    "fragmented binary must reassemble without changing bytes");
        }
        state->push({WsFrameOpcode::Binary, large});
        expect_server_frame(client.get(), 2, large);
        send_masked_frame(client.get(), 8, std::string("\x03\xe8", 2));
        state->wait_for_sent(6);
        {
            std::lock_guard lock(state->mutex);
            require(state->sent[5].opcode == WsFrameOpcode::Close && state->sent[5].payload == std::string("\x03\xe8", 2),
                    "client Close must relay upstream");
        }
    }
    require(logs.str().find("binary frame bytes=257") != std::string::npos, "upstream binary size must log at Debug");
    require(logs.str().find("[INFO] [proxy] route=Dot") != std::string::npos, "routed utterance must log at Info");

    // A new session must also relay an upstream Close and shut down the blocked client reader.
    state = std::make_shared<FakeWsState>();
    UniproxyProxy closing(0, router, logger, [state](std::string_view) { return std::make_unique<FakeWsLink>(state); });
    require(closing.start(), "second proxy must start");
    {
        ProxyRunner runner(closing);
        const Fd client(connect_proxy(closing.bound_port()));
        proxy_handshake(client.get());
        state->push({WsFrameOpcode::Close, std::string("\x03\xe8", 2)});
        expect_server_frame(client.get(), 8, std::string("\x03\xe8", 2));
    }
    // External stop must interrupt an idle session in both directions.
    state = std::make_shared<FakeWsState>();
    UniproxyProxy stopping(0, router, logger, [state](std::string_view) { return std::make_unique<FakeWsLink>(state); });
    require(stopping.start(), "stop-test proxy must start");
    {
        ProxyRunner runner(stopping);
        const Fd client(connect_proxy(stopping.bound_port()));
        proxy_handshake(client.get());
        runner.request_stop();
        std::unique_lock lock(state->mutex);
        require(state->changed.wait_for(lock, 2s, [&] { return state->closed; }), "external stop must close idle upstream");
    }
}

void suppresses_dot_reply_end_to_end_when_enabled() {
    using bridge::WsFrameOpcode;
    auto state = std::make_shared<FakeWsState>();
    std::ostringstream logs;
    core::Logger logger(logs, core::LogLevel::Debug);
    HashedMlClassifier classifier;
    IntentRouter router(&classifier);
    UniproxyProxy proxy(0, router, logger, [state](std::string_view) { return std::make_unique<FakeWsLink>(state); },
                        [state](const RouteDecision& decision) {
        std::lock_guard lock(state->mutex);
        state->decisions.push_back(decision);
        state->changed.notify_all();
    }, /*suppress_dot_responses=*/true);
    require(proxy.start() && proxy.bound_port() != 0, "intercepting proxy must bind an ephemeral loopback port");
    {
        ProxyRunner runner(proxy);
        const Fd client(connect_proxy(proxy.bound_port()));
        proxy_handshake(client.get());
        const std::string asr = R"({"directive":{"header":{"namespace":"ASR","name":"Result","refMessageId":"ref-1"},"payload":{"endOfUtt":true,"recognition":[{"normalized":"Поручи доту проверить почту"}]}}})";
        const std::string tts = R"({"directive":{"header":{"namespace":"TTS","name":"Speak","refMessageId":"ref-OTHER","streamId":3},"payload":{}}})";
        const std::string binary = std::string("\x00\x00\x00\x03", 4) + "audio";
        const std::string alice = R"({"directive":{"header":{"namespace":"Vins","name":"VinsResponse","refMessageId":"ref-2"},"payload":{}}})";
        state->push({WsFrameOpcode::Text, asr});
        state->push({WsFrameOpcode::Text, tts});
        state->push({WsFrameOpcode::Binary, binary});
        state->push({WsFrameOpcode::Text, R"({"streamcontrol":{"streamId":3}})"});
        state->push({WsFrameOpcode::Text, alice});
        expect_server_frame(client.get(), 1, asr);
        // The next visible frame is Alice's: no Dot directive, audio or streamcontrol may leak.
        expect_server_frame(client.get(), 1, alice);
        {
            std::lock_guard lock(state->mutex);
            require(state->decisions.size() == 1 && state->decisions[0].target == RouteTarget::Dot &&
                    state->decisions[0].forwarded_text == "проверить почту",
                     "final ASR must notify observer once with cleaned Dot payload");
        }
        state->push({WsFrameOpcode::Binary, binary});
        expect_server_frame(client.get(), 2, binary);
    }
    require(logs.str().find("suppressed directive ns=TTS name=Speak") != std::string::npos &&
            logs.str().find("suppressed binary TTS bytes=9") != std::string::npos,
            "suppressed directives and binary TTS must log at Debug");
}

void notifies_alice_activity_on_voice_input_and_alice_tts_only() {
    using bridge::WsFrameOpcode;
    auto state = std::make_shared<FakeWsState>();
    std::ostringstream logs;
    core::Logger logger(logs);
    HashedMlClassifier classifier;
    IntentRouter router(&classifier);
    std::atomic<int> activity_count{0};
    UniproxyProxy proxy(0, router, logger,
                        [state](std::string_view) { return std::make_unique<FakeWsLink>(state); },
                        {}, /*suppress_dot_responses=*/true, {}, {}, {}, {}, [&] {
        if (activity_count.fetch_add(1) == 0) throw std::runtime_error("activity observer error");
    });
    require(proxy.start(), "activity proxy must bind a loopback port");
    ProxyRunner runner(proxy);
    const Fd client(connect_proxy(proxy.bound_port()));
    proxy_handshake(client.get());

    send_masked_frame(client.get(), 1, R"({"event":{"header":{"namespace":"ASR","name":"VoiceInput"}}})");
    state->wait_for_sent(1);
    require(activity_count.load() == 1, "client VoiceInput must notify Alice activity even if observer throws");
    send_masked_frame(client.get(), 1, R"({"event":{"header":{"namespace":"ASR","name":"Recognize"}}})");
    state->wait_for_sent(2);
    require(activity_count.load() == 2, "client Recognize must notify Alice activity");
    send_masked_frame(client.get(), 1, R"({"event":{"header":{"namespace":"System","name":"Ping"}}})");
    send_masked_frame(client.get(), 2, "microphone audio");
    state->wait_for_sent(4);
    require(activity_count.load() == 2, "unrelated client events and microphone audio must not notify activity");

    const std::string ack = R"({"directive":{"header":{"namespace":"System","name":"InputStartAck","refMessageId":"alice"},"payload":{}}})";
    state->push({WsFrameOpcode::Text, ack});
    expect_server_frame(client.get(), 1, ack);
    require(activity_count.load() == 3, "unsuppressed InputStartAck must notify Alice activity");
    const auto speak = tts_speak("alice", 7);
    state->push({WsFrameOpcode::Text, speak});
    expect_server_frame(client.get(), 1, speak);
    require(activity_count.load() == 4, "unsuppressed Alice TTS.Speak must notify activity");
    const std::string audio = std::string("\x00\x00\x00\x07", 4) + "audio";
    state->push({WsFrameOpcode::Binary, audio});
    expect_server_frame(client.get(), 2, audio);
    require(activity_count.load() == 5, "unsuppressed Alice audio must extend activity");

    const std::string asr = R"({"directive":{"header":{"namespace":"ASR","name":"Result","refMessageId":"dot"},"payload":{"endOfUtt":true,"recognition":[{"normalized":"Дот, проверь почту"}]}}})";
    const std::string dot_ack = R"({"directive":{"header":{"namespace":"System","name":"InputStartAck","refMessageId":"dot"},"payload":{}}})";
    state->push({WsFrameOpcode::Text, asr});
    state->push({WsFrameOpcode::Text, dot_ack});
    state->push({WsFrameOpcode::Text, tts_speak("dot-other", 8)});
    state->push({WsFrameOpcode::Binary, std::string("\x00\x00\x00\x08", 4) + "Dot audio"});
    state->push({WsFrameOpcode::Text, R"({"streamcontrol":{"streamId":8}})"});
    state->push({WsFrameOpcode::Pong, "suppression barrier"});
    expect_server_frame(client.get(), 1, asr);
    expect_server_frame(client.get(), 10, "suppression barrier");
    require(activity_count.load() == 5, "suppressed Dot directives and audio must not notify Alice activity");

    auto synthesis = std::async(std::launch::async, [&] { return proxy.synthesize_tts("Дот", "zahar", 2000); });
    const auto message_id = tts_request_id(state, 5);
    require(activity_count.load() == 5, "synthetic TTS.Generate must not notify Alice activity");
    state->push({WsFrameOpcode::Text, tts_speak(message_id, 42)});
    state->push({WsFrameOpcode::Binary, std::string("\x00\x00\x00\x2a", 4) + "PCM1"});
    state->push({WsFrameOpcode::Text, R"({"streamcontrol":{"streamId":42}})"});
    state->push({WsFrameOpcode::Pong, "synthetic barrier"});
    expect_server_frame(client.get(), 10, "synthetic barrier");
    require(synthesis.get().ok, "synthetic TTS must still succeed during suppression");
    require(activity_count.load() == 5, "intercepted synthetic TTS replies must not notify Alice activity");
}

void suppresses_silent_close_replies_but_preserves_follow_up_household() {
    using bridge::WsFrameOpcode;
    const std::tuple<std::string_view, bool, bool, std::string_view> cases[]{
        {"Спасибо", false, true, "follow-up exit"},
        {"Отмена", true, true, "awaiting dot cancelled"},
        {"Какая погода", false, false, "household fast-path"},
        {"Поставь таймер", false, false, "household fast-path"},
    };
    for (const auto& [text, awaiting, silent_close, reason] : cases) {
        auto state = std::make_shared<FakeWsState>();
        std::ostringstream logs;
        core::Logger logger(logs);
        HashedMlClassifier classifier;
        IntentRouter router(&classifier);
        UniproxyProxy proxy(0, router, logger,
                            [state](std::string_view) { return std::make_unique<FakeWsLink>(state); },
                            [state](const RouteDecision& decision) {
            std::lock_guard lock(state->mutex);
            state->decisions.push_back(decision);
        }, /*suppress_dot_responses=*/true, {}, [] { return true; }, [awaiting] { return awaiting; });
        require(proxy.start(), "silent-close proxy must bind a loopback port");
        {
            ProxyRunner runner(proxy);
            const Fd client(connect_proxy(proxy.bound_port()));
            proxy_handshake(client.get());
            const auto asr = nlohmann::json{{"directive", {
                {"header", {{"namespace", "ASR"}, {"name", "Result"}, {"refMessageId", "ref-close"}}},
                {"payload", {{"endOfUtt", true}, {"recognition", {{{"normalized", text}}}}}}
            }}}.dump();
            const std::string vins = R"({"directive":{"header":{"namespace":"Vins","name":"VinsResponse","refMessageId":"ref-close"},"payload":{}}})";
            const auto speak = tts_speak("ref-OTHER", 3);
            const std::string binary = std::string("\x00\x00\x00\x03", 4) + "audio";
            const std::string control = R"({"streamcontrol":{"streamId":3}})";
            state->push({WsFrameOpcode::Text, asr});
            state->push({WsFrameOpcode::Text, vins});
            state->push({WsFrameOpcode::Text, speak});
            state->push({WsFrameOpcode::Binary, binary});
            state->push({WsFrameOpcode::Text, control});
            state->push({WsFrameOpcode::Pong, "reply barrier"});
            expect_server_frame(client.get(), 1, asr);
            if (!silent_close) {
                expect_server_frame(client.get(), 1, vins);
                expect_server_frame(client.get(), 1, speak);
                expect_server_frame(client.get(), 2, binary);
                expect_server_frame(client.get(), 1, control);
            }
            // Reaching the barrier proves silent-close replies leaked no frames.
            expect_server_frame(client.get(), 10, "reply barrier");
            std::lock_guard lock(state->mutex);
            require(state->decisions.size() == 1, "final ASR must notify the observer exactly once");
            const auto& decision = state->decisions.front();
            require(decision.target == RouteTarget::Alice && decision.reason == reason &&
                    decision.silent_close == silent_close && !decision.needs_task_prompt &&
                    !decision.read_notifications && !decision.clear_notifications &&
                    decision.forwarded_text == (silent_close ? std::string_view{} : text),
                    "silent close must notify without a Slack task; household must preserve its query");
        }
        require(logs.str().find("route=Alice utterance=" + std::string(text)) != std::string::npos &&
                logs.str().find("reason=" + std::string(reason)) != std::string::npos,
                "silent-close and household routes must retain Alice routing logs");
    }
}

void suppresses_accidental_wake_word_while_busy_with_dot() {
    using bridge::WsFrameOpcode;
    auto state = std::make_shared<FakeWsState>();
    std::ostringstream logs;
    core::Logger logger(logs);
    IntentRouter router;
    std::atomic<bool> busy{true};
    std::atomic<int> utterance_count{0};
    UniproxyProxy proxy(0, router, logger, [state](std::string_view) { return std::make_unique<FakeWsLink>(state); },
                        [&](const RouteDecision& decision) {
        require(decision.target == RouteTarget::Alice, "free weather utterance must route to Alice");
        utterance_count.fetch_add(1);
    }, /*suppress_dot_responses=*/true, [&] { return busy.load(); });
    require(proxy.start(), "busy-check proxy must start on loopback");
    {
        ProxyRunner runner(proxy);
        const Fd client(connect_proxy(proxy.bound_port()));
        proxy_handshake(client.get());
        const std::string busy_asr = R"({"directive":{"header":{"namespace":"ASR","name":"Result","refMessageId":"ref-busy"},"payload":{"endOfUtt":true,"recognition":[{"normalized":"Какая погода"}]}}})";
        const std::string busy_vins = R"({"directive":{"header":{"namespace":"Vins","name":"VinsResponse","refMessageId":"ref-busy"},"payload":{}}})";
        const std::string binary = std::string("\x00\x00\x00\x09", 4) + "audio";
        state->push({WsFrameOpcode::Text, busy_asr});
        state->push({WsFrameOpcode::Text, busy_vins});
        state->push({WsFrameOpcode::Text, tts_speak("ref-busy-OTHER", 9)});
        state->push({WsFrameOpcode::Binary, binary});
        state->push({WsFrameOpcode::Text, R"({"streamcontrol":{"streamId":9}})"});
        state->push({WsFrameOpcode::Pong, "busy barrier"});
        expect_server_frame(client.get(), 1, busy_asr);
        // A visible barrier proves no Vins, TTS, binary or streamcontrol frame leaked.
        expect_server_frame(client.get(), 10, "busy barrier");
        require(utterance_count.load() == 0, "busy ASR must not notify the utterance observer");

        busy.store(false);
        const std::string free_asr = R"({"directive":{"header":{"namespace":"ASR","name":"Result","refMessageId":"ref-free"},"payload":{"endOfUtt":true,"recognition":[{"normalized":"Какая погода"}]}}})";
        const std::string free_vins = R"({"directive":{"header":{"namespace":"Vins","name":"VinsResponse","refMessageId":"ref-free"},"payload":{}}})";
        state->push({WsFrameOpcode::Text, free_asr});
        state->push({WsFrameOpcode::Text, free_vins});
        expect_server_frame(client.get(), 1, free_asr);
        expect_server_frame(client.get(), 1, free_vins);
        require(utterance_count.load() == 1, "free ASR must resume normal routing and observer notification");
    }
    require(logs.str().find("[INFO] [proxy] Busy with Dot; suppressing wake-word utterance=Какая погода") != std::string::npos,
            "busy wake-word suppression must log the utterance at Info");
}

void synthesizes_tts_via_active_upstream_without_leaking_frames_to_client() {
    using bridge::WsFrameOpcode;
    auto state = std::make_shared<FakeWsState>();
    std::ostringstream logs;
    core::Logger logger(logs);
    IntentRouter router;
    UniproxyProxy proxy(0, router, logger, [state](std::string_view) { return std::make_unique<FakeWsLink>(state); },
                        {}, /*suppress_dot_responses=*/true);
    require(proxy.start(), "TTS proxy must start on loopback");
    ProxyRunner runner(proxy);
    const Fd client(connect_proxy(proxy.bound_port()));
    proxy_handshake(client.get());
    const std::string dot_asr = R"({"directive":{"header":{"namespace":"ASR","name":"Result","refMessageId":"ref-dot"},"payload":{"endOfUtt":true,"recognition":[{"normalized":"Дот, проверь почту"}]}}})";
    state->push({WsFrameOpcode::Text, dot_asr});
    expect_server_frame(client.get(), 1, dot_asr);
    auto synthesis = std::async(std::launch::async, [&] { return proxy.synthesize_tts("Привет", "zahar", 2000); });
    state->wait_for_sent(1);
    std::string message_id;
    {
        std::lock_guard lock(state->mutex);
        require(state->sent[0].opcode == WsFrameOpcode::Text, "Generate must be a Text frame");
        const auto request = nlohmann::json::parse(state->sent[0].payload);
        message_id = request.at("event").at("header").at("messageId").get<std::string>();
        require_valid_uuid_v4(message_id);
        require(request.at("event").at("header").at("namespace") == "TTS" &&
                request.at("event").at("header").at("name") == "Generate" &&
                request.at("event").at("payload").at("text") == "Привет" &&
                request.at("event").at("payload").at("voice") == "zahar" &&
                request.at("event").at("payload").at("format") == "audio/x-pcm;bit=16;rate=48000",
                "upstream must receive the synthetic 48 kHz TTS request");
    }
    state->push({WsFrameOpcode::Text, tts_speak(message_id, 42)});
    const std::string prefix("\x00\x00\x00\x2a", 4);
    state->push({WsFrameOpcode::Binary, prefix + "PCM1"});
    state->push({WsFrameOpcode::Binary, prefix + "PCM2"});
    state->push({WsFrameOpcode::Text, R"({"streamcontrol":{"streamId":42}})"});
    state->push({WsFrameOpcode::Text, "normal-alice-frame"});
    const auto tts = synthesis.get();
    require(tts.ok && tts.error.empty(), "native TTS must succeed");
    require(tts.wav_bytes.size() == 44 + 8 && tts.wav_bytes.substr(44) == "PCM1PCM2",
            "native TTS must strip every streamId prefix and concatenate only PCM");
    require(tts.wav_bytes.substr(24, 4) == std::string("\x80\xbb\x00\x00", 4),
            "native TTS WAV header must encode 48000 Hz at bytes 24..27");
    // The first client frame proves Speak, both binary chunks and streamcontrol were intercepted.
    expect_server_frame(client.get(), 1, "normal-alice-frame");
}

void completes_tts_on_chunk_idle_without_json_stream_control() {
    using bridge::WsFrameOpcode;
    auto state = std::make_shared<FakeWsState>();
    std::ostringstream logs;
    core::Logger logger(logs);
    IntentRouter router;
    UniproxyProxy proxy(0, router, logger, [state](std::string_view) { return std::make_unique<FakeWsLink>(state); });
    require(proxy.start(), "chunk-idle TTS proxy must start");
    ProxyRunner runner(proxy);
    const Fd client(connect_proxy(proxy.bound_port()));
    proxy_handshake(client.get());
    const auto started = std::chrono::steady_clock::now();
    auto synthesis = std::async(std::launch::async, [&] {
        return proxy.synthesize_tts("Факт", "zahar", /*timeout_ms=*/5000, /*chunk_idle_ms=*/80);
    });
    const auto message_id = tts_request_id(state, 1);
    {
        std::lock_guard lock(state->mutex);
        const auto request = nlohmann::json::parse(state->sent[0].payload);
        require(request.at("event").at("header").at("namespace") == "TTS" &&
                request.at("event").at("header").at("name") == "Generate",
                "upstream must receive TTS.Generate before returning audio");
    }
    state->push({WsFrameOpcode::Text, tts_speak(message_id, 20)});
    const std::string prefix("\x00\x00\x00\x14", 4);
    state->push({WsFrameOpcode::Binary, prefix + "ZAHAR1"});
    state->push({WsFrameOpcode::Binary, prefix + "ZAHAR2"});
    // Proto mode does not send JSON streamcontrol after the PCM burst.
    const auto tts = synthesis.get();
    require(tts.ok, "chunk idle must complete TTS successfully without JSON streamcontrol");
    require(std::chrono::steady_clock::now() - started < 1000ms,
            "chunk idle must complete TTS well before the 5000 ms total timeout");
    require(tts.wav_bytes.substr(44) == "ZAHAR1ZAHAR2", "chunk-idle completion must preserve both PCM chunks");
}

void fails_fast_on_system_exception_for_synthetic_tts() {
    using bridge::WsFrameOpcode;
    auto state = std::make_shared<FakeWsState>();
    std::ostringstream logs;
    core::Logger logger(logs);
    IntentRouter router;
    UniproxyProxy proxy(0, router, logger, [state](std::string_view) { return std::make_unique<FakeWsLink>(state); });
    require(proxy.start(), "TTS exception-test proxy must start");
    ProxyRunner runner(proxy);
    const Fd client(connect_proxy(proxy.bound_port()));
    proxy_handshake(client.get());
    const auto started = std::chrono::steady_clock::now();
    auto synthesis = std::async(std::launch::async, [&] { return proxy.synthesize_tts("Привет", "zahar", 5000); });
    const auto message_id = tts_request_id(state, 1);
    const auto exception = nlohmann::json{{"directive", {
        {"header", {{"namespace", "System"}, {"name", "EventException"}, {"refMessageId", message_id}}},
        {"payload", {{"error", {{"message", "bad voice"}}}}}
    }}}.dump();
    state->push({WsFrameOpcode::Text, exception});
    const auto result = synthesis.get();
    require(std::chrono::steady_clock::now() - started < 500ms,
            "System exception must fail synthetic TTS in under 500 ms rather than wait for its 5000 ms timeout");
    require(!result.ok && result.error.find("System.EventException") != std::string::npos,
            "synthetic TTS must report the System.EventException directive as an error");
    state->push({WsFrameOpcode::Text, "normal-alice-frame"});
    // The next visible frame proves the synthetic exception was not leaked to maind.
    expect_server_frame(client.get(), 1, "normal-alice-frame");
}

void handles_tts_timeout_empty_audio_size_limit_and_disconnect() {
    using bridge::WsFrameOpcode;
    auto state = std::make_shared<FakeWsState>();
    std::ostringstream logs;
    core::Logger logger(logs);
    IntentRouter router;
    UniproxyProxy proxy(0, router, logger, [state](std::string_view) { return std::make_unique<FakeWsLink>(state); });
    require(!proxy.synthesize_tts("no session").ok, "TTS without an active session must fail promptly");
    require(proxy.start(), "TTS failure-test proxy must start");
    ProxyRunner runner(proxy);
    const Fd client(connect_proxy(proxy.bound_port()));
    proxy_handshake(client.get());
    const auto timeout = proxy.synthesize_tts("timeout", "zahar", 20);
    require(!timeout.ok && timeout.wav_bytes.empty() && timeout.error == "Uniproxy TTS timed out", "TTS wait must time out");
    const auto timed_out_id = tts_request_id(state, 1);
    state->push({WsFrameOpcode::Text, tts_speak(timed_out_id, 42)});
    const std::string prefix("\x00\x00\x00\x2a", 4);
    state->push({WsFrameOpcode::Binary, prefix + "late"});
    state->push({WsFrameOpcode::Text, R"({"streamcontrol":{"streamId":42}})"});
    state->push({WsFrameOpcode::Text, "after-timeout"});
    expect_server_frame(client.get(), 1, "after-timeout");

    auto empty = std::async(std::launch::async, [&] { return proxy.synthesize_tts("empty", "custom", 2000); });
    const auto empty_id = tts_request_id(state, 2);
    require(empty_id != timed_out_id, "TTS message IDs must be unique across requests");
    state->push({WsFrameOpcode::Text, tts_speak(empty_id, 42)});
    state->push({WsFrameOpcode::Text, R"({"streamcontrol":{"streamId":42}})"});
    const auto empty_result = empty.get();
    require(!empty_result.ok && empty_result.wav_bytes.empty() && empty_result.error == "Uniproxy TTS returned no audio",
            "stream completion without PCM must fail rather than play an empty WAV");

    auto oversized = std::async(std::launch::async, [&] { return proxy.synthesize_tts("large", "zahar", 2000); });
    state->push({WsFrameOpcode::Text, tts_speak(tts_request_id(state, 3), 42)});
    const std::string chunk = prefix + std::string(4 * 1024 * 1024 - 4, 'a');
    for (unsigned i = 0; i < 4; ++i) state->push({WsFrameOpcode::Binary, chunk});
    state->push({WsFrameOpcode::Binary, prefix + std::string(16, 'a')});
    state->push({WsFrameOpcode::Text, "at-size-limit"});
    expect_server_frame(client.get(), 1, "at-size-limit");
    require(oversized.wait_for(0ms) == std::future_status::timeout, "exactly 16 MiB must remain valid until completion");
    state->push({WsFrameOpcode::Binary, prefix + "a"});
    const auto oversized_result = oversized.get();
    require(!oversized_result.ok && oversized_result.wav_bytes.empty() &&
            oversized_result.error == "Uniproxy TTS audio exceeds 16 MiB", "PCM beyond 16 MiB must fail without partial WAV");
    state->push({WsFrameOpcode::Text, R"({"streamcontrol":{"streamId":42}})"});
    state->push({WsFrameOpcode::Text, "after-size-limit"});
    expect_server_frame(client.get(), 1, "after-size-limit");

    auto disconnected = std::async(std::launch::async, [&] { return proxy.synthesize_tts("disconnect", "zahar", 2000); });
    tts_request_id(state, 4);
    FakeWsLink(state).close();
    require(disconnected.wait_for(1s) == std::future_status::ready, "disconnect must wake TTS before its timeout");
    const auto closed = disconnected.get();
    require(!closed.ok && closed.wav_bytes.empty() && closed.error == "Uniproxy session closed",
            "disconnect must report the session closure to pending TTS");
    require(!proxy.synthesize_tts("after disconnect").ok, "closed upstream must no longer be available to TTS");
}

void keeps_concurrent_tts_streams_isolated() {
    using bridge::WsFrameOpcode;
    auto state = std::make_shared<FakeWsState>();
    std::ostringstream logs;
    core::Logger logger(logs);
    IntentRouter router;
    UniproxyProxy proxy(0, router, logger, [state](std::string_view) { return std::make_unique<FakeWsLink>(state); });
    require(proxy.start(), "concurrent TTS proxy must start");
    ProxyRunner runner(proxy);
    const Fd client(connect_proxy(proxy.bound_port()));
    proxy_handshake(client.get());
    auto first = std::async(std::launch::async, [&] { return proxy.synthesize_tts("first", "zahar", 2000); });
    const auto first_id = tts_request_id(state, 1);
    auto second = std::async(std::launch::async, [&] { return proxy.synthesize_tts("second", "zahar", 2000); });
    const auto second_id = tts_request_id(state, 2);
    require(first_id != second_id, "concurrent TTS requests must have distinct message IDs");
    send_masked_frame(client.get(), 1, "normal-maind-request");
    state->wait_for_sent(3);
    {
        std::lock_guard lock(state->mutex);
        require(state->sent[2].payload == "normal-maind-request", "client relay must work while TTS requests are pending");
    }
    state->push({WsFrameOpcode::Text, tts_speak(second_id, 43)});
    state->push({WsFrameOpcode::Text, tts_speak(first_id, 42)});
    state->push({WsFrameOpcode::Binary, std::string("\x00\x00\x00\x2b", 4) + "second"});
    state->push({WsFrameOpcode::Binary, std::string("\x00\x00\x00\x2a", 4) + "first"});
    state->push({WsFrameOpcode::Text, R"({"streamcontrol":{"streamId":43}})"});
    state->push({WsFrameOpcode::Text, R"({"streamcontrol":{"streamId":42}})"});
    state->push({WsFrameOpcode::Binary, std::string("\x00\x00\x00\x2c", 4) + "alice"});
    const auto first_result = first.get();
    const auto second_result = second.get();
    require(first_result.ok && second_result.ok && first_result.wav_bytes.substr(44) == "first" &&
            second_result.wav_bytes.substr(44) == "second", "out-of-order TTS responses must remain isolated by stream ID");
    expect_server_frame(client.get(), 2, std::string("\x00\x00\x00\x2c", 4) + "alice");
}

void upstream_dialer_fails_closed_without_ca_or_wss() {
    std::ostringstream logs;
    core::Logger logger(logs);
    for (const auto url : {"ws://127.0.0.1/uni.ws", "wss://", "wss://host:0/uni.ws", "wss://host/path\r\nInjected: yes"}) {
        auto dialer = make_mbedtls_upstream_dialer(url, "", logger);
        require(!dialer("/uni.ws"), "invalid WSS URLs must fail closed without connecting");
    }
    const Fd listener(::socket(AF_INET, SOCK_STREAM, 0));
    require(listener.get() >= 0, "CA guard listener must open");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
            ::listen(listener.get(), 8) == 0, "CA guard listener must bind");
    socklen_t size = sizeof(address);
    require(::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &size) == 0,
            "CA guard port must be available");
    const auto url = "wss://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/uni.ws";
    for (const auto ca : {"", "/nonexistent-dot-station-ca.pem"}) {
        auto dialer = make_mbedtls_upstream_dialer(url, ca, logger);
        require(!dialer("/uni.ws"), "missing CA must fail closed before connecting");
        pollfd incoming{listener.get(), POLLIN, 0};
        require(::poll(&incoming, 1, 0) == 0, "missing CA must fail before opening any upstream socket");
    }
}

} // namespace

int main() {
    const std::vector<std::pair<const char*, std::function<void()>>> tests{
        {"HashedMlClassifier.MatchesPythonGoldenParityBitForBit", matches_python_golden_parity_bit_for_bit},
        {"HashedMlClassifier.StripsExplicitDotWrapperCleanly", strips_explicit_dot_wrapper_cleanly},
        {"IntentRouter.FollowUpContinuesShortRepliesAndSilentlyClosesExplicitExits", follow_up_continues_short_replies_and_silently_closes_explicit_exits},
        {"IntentRouter.RoutesRfcAcceptanceCasesAndBareDotInvocation", routes_rfc_acceptance_cases_and_bare_dot_invocation},
        {"IntentRouter.RoutesNotificationReadAndClearOnlyWhenUnread", routes_notification_read_and_clear_only_when_unread},
        {"IntentRouter.UsesClassifierExplicitFlagAndPreservesPayload", uses_classifier_explicit_flag_and_preserves_payload},
        {"IntentRouter.FastPathsHouseholdCommandsOnlyDuringFollowUp", fast_paths_household_commands_only_during_follow_up},
        {"IntentRouter.ContinuesActiveDotFollowUpAndRespectsExitAndHousehold", continues_active_dot_follow_up_and_respects_exit_and_household},
        {"IntentRouter.DelegatesAmbiguousQueriesToClassifier", delegates_ambiguous_queries_to_classifier},
        {"IntentRouter.FailsOpenToAliceOnClassifierErrorOrTimeout", fails_open_to_alice_on_classifier_error_or_timeout},
        {"HttpRouteClassifier.ParsesValidJsonAndFailsOpenOnMalformedOrSlowServer", parses_valid_json_and_fails_open_on_malformed_or_slow_server},
        {"HttpRouteClassifier.RejectsInvalidEndpointsAndBoundsHttpTimeouts", rejects_invalid_endpoints_and_bounds_http_timeouts},
        {"UniproxyInspector.ExtractsFinalAsrUtteranceAndIgnoresPartial", extracts_final_asr_utterance_and_ignores_partial},
        {"UniproxySuppression.DropsDotVinsAndBinaryTtsWhilePreservingAsrAndAlice", drops_dot_vins_and_binary_tts_while_preserving_asr_and_alice},
        {"UniproxySuppression.SuppressesDifferentRefIdTtsWithinWindowAndExpiresAfter", suppresses_different_ref_id_tts_within_window_and_expires_after},
        {"UniproxySuppression.ParsesDirectiveMetadataAndRejectsInvalidStreamIds", parses_directive_metadata_and_rejects_invalid_stream_ids},
        {"UniproxySuppression.BoundsSuppressionRefsAndStreamsInFifoOrder", bounds_suppression_refs_and_streams_in_fifo_order},
        {"UniproxyTts.GeneratesValidRfc4122UuidV4", generates_valid_rfc4122_uuid_v4},
        {"UniproxyTts.BuildsGenerateEventAndWrapsValidWav", builds_generate_event_and_wraps_valid_wav},
        {"UniproxyProxy.AllowsImmediateRebindOnSamePort", allows_immediate_rebind_on_same_port},
        {"UniproxyProxy.RelaysTextAndBinaryFramesBidirectionallyOverLoopback", relays_text_and_binary_frames_bidirectionally_over_loopback},
        {"UniproxyProxy.SuppressesDotReplyEndToEndWhenEnabled", suppresses_dot_reply_end_to_end_when_enabled},
        {"UniproxyProxy.NotifiesAliceActivityOnVoiceInputAndAliceTtsOnly", notifies_alice_activity_on_voice_input_and_alice_tts_only},
        {"UniproxyProxy.SuppressesSilentCloseRepliesButPreservesFollowUpHousehold", suppresses_silent_close_replies_but_preserves_follow_up_household},
        {"UniproxyProxy.SuppressesAccidentalWakeWordWhileBusyWithDot", suppresses_accidental_wake_word_while_busy_with_dot},
        {"UniproxyProxy.SynthesizesTtsViaActiveUpstreamWithoutLeakingFramesToClient", synthesizes_tts_via_active_upstream_without_leaking_frames_to_client},
        {"UniproxyProxy.CompletesTtsOnChunkIdleWithoutJsonStreamControl", completes_tts_on_chunk_idle_without_json_stream_control},
        {"UniproxyProxy.FailsFastOnSystemExceptionForSyntheticTts", fails_fast_on_system_exception_for_synthetic_tts},
        {"UniproxyProxy.HandlesTtsTimeoutEmptyAudioSizeLimitAndDisconnect", handles_tts_timeout_empty_audio_size_limit_and_disconnect},
        {"UniproxyProxy.KeepsConcurrentTtsStreamsIsolated", keeps_concurrent_tts_streams_isolated},
        {"UniproxyProxy.UpstreamDialerFailsClosedWithoutCaOrWss", upstream_dialer_fails_closed_without_ca_or_wss}
    };
    int failed = 0;
    for (const auto& [name, test] : tests) {
        try {
            test();
            std::cout << "PASS " << name << '\n';
        } catch (const std::exception& error) {
            ++failed;
            std::cerr << "FAIL " << name << ": " << error.what() << '\n';
        }
    }
    return failed == 0 ? 0 : 1;
}

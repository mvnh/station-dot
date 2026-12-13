#include "router/local_classifier.hpp"

#include <algorithm>
#include <charconv>
#include <utility>

namespace dot_station::router {
namespace {

struct Signal {
    std::string_view text;
    int weight;
};

constexpr Signal signals[]{
    {"ваканси", 25}, {"стажировк", 25}, {"резюме", 25}, {"собеседован", 25},
    {"отклик", 25}, {"хедхантер", 25}, {"hh", 25},
    {"сесси", 20}, {"коллоквиум", 20}, {"экзамен", 20}, {"зачет", 20}, {"зачёт", 20},
    {"оценк", 20}, {"скидк", 20}, {"семинар", 20}, {"дедлайн", 20}, {"диплом", 20},
    {"расписани", 20}, {"почт", 20}, {"задач", 20}, {"проект", 20}, {"гитхаб", 20},
    {"репозитор", 20}, {"агент", 20},
    {"у меня", 12}, {"мои ", 12}, {"мой ", 12}, {"моя ", 12}, {"мое ", 12}, {"моё ", 12},
    {"под меня", 12}, {"на моем месте", 12}, {"на моём месте", 12},
    {"проверь", 12}, {"поищи", 12}, {"проанализируй", 12}, {"сравни", 12},
    {"составь план", 12}, {"разберись", 12}, {"монитор", 12}, {"на рынке", 12}, {"рыночк", 12},
    {"что такое", -30}, {"кто такой", -30}, {"кто такая", -30}, {"когда родился", -30},
    {"столица", -30}, {"сколько будет", -30}, {"переведи", -30}, {"синоним", -30}, {"википед", -30},
    {"включи музык", -25}, {"поставь трек", -25}, {"поставь песн", -25}, {"включи радио", -25},
    {"расскажи сказк", -25}, {"анекдот", -25}, {"шутк", -25}, {"новости", -25},
    {"курс доллар", -25}, {"курс евро", -25}, {"пробк", -25}, {"маршрут", -25}
};

void lowercase(std::string& text) noexcept {
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto first = static_cast<unsigned char>(text[i]);
        if (first >= 'A' && first <= 'Z') text[i] += 'a' - 'A';
        else if (first == 0xd0 && i + 1 < text.size()) {
            const auto second = static_cast<unsigned char>(text[i + 1]);
            if (second == 0x81) { // Ё → ё
                text[i] = static_cast<char>(0xd1);
                text[++i] = static_cast<char>(0x91);
            } else if (second >= 0x90 && second <= 0xaf) { // А..Я → а..я
                text[i] = static_cast<char>(second < 0xa0 ? 0xd0 : 0xd1);
                text[++i] = static_cast<char>(second < 0xa0 ? second + 0x20 : second - 0x20);
            }
        }
    }
}

} // namespace

LocalWeightedClassifier::LocalWeightedClassifier(int dot_threshold) : dot_threshold_(dot_threshold) {}

ClassifierResult LocalWeightedClassifier::classify(std::string_view utterance, int /*timeout_ms*/) noexcept {
    try {
        std::string text;
        // Reuse the lowercase buffer for the reason, with room for any signed int score.
        text.reserve(std::max(utterance.size(), std::size_t{40}));
        text.append(utterance);
        lowercase(text);
        int score = 0;
        for (const auto& signal : signals) {
            if (text.find(signal.text) != std::string::npos) score += signal.weight;
        }
        const auto target = score >= dot_threshold_ ? RouteTarget::Dot : RouteTarget::Alice;
        char number[12];
        const auto converted = std::to_chars(number, number + sizeof(number), score);
        text.clear();
        text.append("local classifier score=");
        text.append(number, converted.ptr);
        return {true, target, std::move(text)};
    } catch (...) {
        return {false, RouteTarget::Alice, {}};
    }
}

} // namespace dot_station::router

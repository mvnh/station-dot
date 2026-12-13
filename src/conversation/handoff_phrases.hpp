#pragma once

#include <array>
#include <cstddef>
#include <string_view>

namespace dot_station::conversation {

class HandoffPhraseSelector {
public:
    std::string_view next() noexcept {
        constexpr std::array<std::string_view, 3> phrases{
            "С этим лучше справится Дот",
            "Зову Дота на помощь",
            "Передаю задачу Доту",
        };
        const auto phrase = phrases[index_];
        index_ = (index_ + 1) % phrases.size();
        return phrase;
    }

private:
    std::size_t index_ = 0;
};

} // namespace dot_station::conversation

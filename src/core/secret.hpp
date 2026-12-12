#pragma once

#include <iosfwd>
#include <string>
#include <string_view>

namespace dot_station::core {

class Secret {
public:
    Secret() = default;
    explicit Secret(std::string value);
    ~Secret();

    Secret(const Secret& other);
    Secret& operator=(const Secret& other);
    Secret(Secret&& other);
    Secret& operator=(Secret&& other);

    bool empty() const noexcept;
    std::string_view value() const noexcept;
    std::string_view masked() const noexcept;

    friend std::ostream& operator<<(std::ostream& os, const Secret& s);

private:
    void wipe() noexcept;
    std::string value_;
};

} // namespace dot_station::core

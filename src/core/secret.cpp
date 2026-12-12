#include "core/secret.hpp"

#include <ostream>
#include <utility>

namespace dot_station::core {

Secret::Secret(std::string value) : value_(std::move(value)) {}

Secret::~Secret() {
    wipe();
}

Secret::Secret(const Secret& other) : value_(other.value_) {}

Secret& Secret::operator=(const Secret& other) {
    if (this != &other) {
        wipe();
        value_ = other.value_;
    }
    return *this;
}

// Copy before wiping so moved-from small-string storage is scrubbed as well.
Secret::Secret(Secret&& other) : value_(other.value_) {
    other.wipe();
}

Secret& Secret::operator=(Secret&& other) {
    if (this != &other) {
        wipe();
        value_ = other.value_;
        other.wipe();
    }
    return *this;
}

void Secret::wipe() noexcept {
    volatile char* bytes = value_.data();
    for (std::size_t i = 0; i < value_.size(); ++i) {
        bytes[i] = 0;
    }
    value_.clear();
}

bool Secret::empty() const noexcept {
    return value_.empty();
}

std::string_view Secret::value() const noexcept {
    return value_;
}

std::string_view Secret::masked() const noexcept {
    return empty() ? "" : "[REDACTED]";
}

std::ostream& operator<<(std::ostream& os, const Secret& s) {
    return os << s.masked();
}

} // namespace dot_station::core

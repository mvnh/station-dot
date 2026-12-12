#include "core/logger.hpp"

#include <ostream>

namespace dot_station::core {
namespace {

std::string_view level_name(LogLevel level) {
    switch (level) {
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info: return "INFO";
    case LogLevel::Warn: return "WARN";
    case LogLevel::Error: return "ERROR";
    }
    return "UNKNOWN";
}

} // namespace

Logger::Logger(std::ostream& out, LogLevel min_level) : out_(out), min_level_(min_level) {}

void Logger::set_level(LogLevel level) noexcept {
    const std::lock_guard lock(mutex_);
    min_level_ = level;
}

void Logger::log(LogLevel level, std::string_view component, std::string_view message) {
    const std::lock_guard lock(mutex_);
    if (level < min_level_) {
        return;
    }
    out_ << '[' << level_name(level) << "] [" << component << "] " << message << '\n';
    out_.flush();
}

void Logger::debug(std::string_view component, std::string_view message) {
    log(LogLevel::Debug, component, message);
}

void Logger::info(std::string_view component, std::string_view message) {
    log(LogLevel::Info, component, message);
}

void Logger::warn(std::string_view component, std::string_view message) {
    log(LogLevel::Warn, component, message);
}

void Logger::error(std::string_view component, std::string_view message) {
    log(LogLevel::Error, component, message);
}

} // namespace dot_station::core

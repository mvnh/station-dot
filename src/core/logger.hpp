#pragma once

#include <iosfwd>
#include <mutex>
#include <string_view>

namespace dot_station::core {

enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };

class Logger {
public:
    explicit Logger(std::ostream& out, LogLevel min_level = LogLevel::Info);
    void set_level(LogLevel level) noexcept;
    void log(LogLevel level, std::string_view component, std::string_view message);
    void debug(std::string_view component, std::string_view message);
    void info(std::string_view component, std::string_view message);
    void warn(std::string_view component, std::string_view message);
    void error(std::string_view component, std::string_view message);

private:
    std::ostream& out_;
    LogLevel min_level_;
    std::mutex mutex_;
};

} // namespace dot_station::core

#pragma once

#include <cstddef>
#include <deque>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hyprptr {

enum class LogLevel { Trace = 0, Debug = 1, Info = 2, Warn = 3, Error = 4 };
std::optional<LogLevel> log_level_from_string(std::string_view name);
std::string_view to_string(LogLevel level);

class Logger {
public:
    static Logger& instance();
    // An empty file path disables file logging. Throws if a requested file cannot be opened.
    void configure(LogLevel level, const std::string& file_path, bool also_stderr = false);
    void log(LogLevel level, std::string_view tag, std::string_view msg);
    std::vector<std::string> recent_lines(size_t max_count = 256) const;
    std::string last_line() const;

private:
    Logger() = default;
    mutable std::mutex mutex_;
    LogLevel level_ = LogLevel::Info;
    std::ofstream file_;
    bool also_stderr_ = false;
    std::deque<std::string> lines_;
};

inline void log_trace(std::string_view tag, std::string_view msg) {
    Logger::instance().log(LogLevel::Trace, tag, msg);
}
inline void log_debug(std::string_view tag, std::string_view msg) {
    Logger::instance().log(LogLevel::Debug, tag, msg);
}
inline void log_info(std::string_view tag, std::string_view msg) {
    Logger::instance().log(LogLevel::Info, tag, msg);
}
inline void log_warn(std::string_view tag, std::string_view msg) {
    Logger::instance().log(LogLevel::Warn, tag, msg);
}
inline void log_error(std::string_view tag, std::string_view msg) {
    Logger::instance().log(LogLevel::Error, tag, msg);
}

} // namespace hyprptr

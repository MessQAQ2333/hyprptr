#include "hyprptr/log.hpp"

#include <algorithm>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace hyprptr {

std::string_view to_string(LogLevel level) {
    switch (level) {
        case LogLevel::Trace: return "trace";
        case LogLevel::Debug: return "debug";
        case LogLevel::Info: return "info";
        case LogLevel::Warn: return "warn";
        case LogLevel::Error: return "error";
    }
    return "unknown";
}

std::optional<LogLevel> log_level_from_string(std::string_view name) {
    for (auto level : {LogLevel::Trace, LogLevel::Debug, LogLevel::Info, LogLevel::Warn, LogLevel::Error}) {
        if (to_string(level) == name)
            return level;
    }
    return std::nullopt;
}

Logger& Logger::instance() {
    static Logger logger;
    return logger;
}

void Logger::configure(LogLevel level, const std::string& file_path, bool also_stderr) {
    std::ofstream file;
    if (!file_path.empty()) {
        file.open(file_path, std::ios::app);
        if (!file)
            throw std::runtime_error("cannot open log file " + file_path);
    }
    std::scoped_lock lock(mutex_);
    level_ = level;
    file_ = std::move(file);
    also_stderr_ = also_stderr;
}

void Logger::log(LogLevel level, std::string_view tag, std::string_view msg) {
    std::scoped_lock lock(mutex_);
    if (level < level_)
        return;

    const auto now = std::time(nullptr);
    std::tm local_time{};
    localtime_r(&now, &local_time);
    std::ostringstream line;
    line << std::put_time(&local_time, "%Y-%m-%d %H:%M:%S")
         << " [" << to_string(level) << "] [" << tag << "] " << msg;
    lines_.push_back(std::move(line).str());
    if (lines_.size() > 256)
        lines_.pop_front();
    if (file_.is_open())
        file_ << lines_.back() << std::endl;
    if (also_stderr_)
        std::cerr << lines_.back() << '\n';
}

std::vector<std::string> Logger::recent_lines(size_t max_count) const {
    std::scoped_lock lock(mutex_);
    const auto count = std::min(max_count, lines_.size());
    return {lines_.end() - static_cast<std::ptrdiff_t>(count), lines_.end()};
}

std::string Logger::last_line() const {
    std::scoped_lock lock(mutex_);
    return lines_.empty() ? std::string{} : lines_.back();
}

} // namespace hyprptr

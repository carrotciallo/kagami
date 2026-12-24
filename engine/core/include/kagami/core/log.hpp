// SPDX-License-Identifier: Apache-2.0
#pragma once

// Minimal thread-safe logging to stderr, and to a file if there is one (log_file.hpp). Formatting
// happens only when the level is enabled. Not for per-frame hot paths: formatting allocates.

#include <cstdint>
#include <format>
#include <string_view>
#include <utility>

namespace kagami {

enum class LogLevel : std::uint8_t { Trace, Debug, Info, Warn, Error };

void setLogLevel(LogLevel level) noexcept;
[[nodiscard]] LogLevel logLevel() noexcept;
/// Messages of LogLevel::Error since the start.
[[nodiscard]] std::uint64_t loggedErrors() noexcept;

namespace detail {
void writeLog(LogLevel level, std::string_view message) noexcept;
} // namespace detail

template <typename... Args>
void log(LogLevel level, std::format_string<Args...> format, Args&&... args) {
    if (level < logLevel()) {
        return;
    }
    detail::writeLog(level, std::format(format, std::forward<Args>(args)...));
}

template <typename... Args>
void logInfo(std::format_string<Args...> format, Args&&... args) {
    log(LogLevel::Info, format, std::forward<Args>(args)...);
}

template <typename... Args>
void logWarn(std::format_string<Args...> format, Args&&... args) {
    log(LogLevel::Warn, format, std::forward<Args>(args)...);
}

template <typename... Args>
void logError(std::format_string<Args...> format, Args&&... args) {
    log(LogLevel::Error, format, std::forward<Args>(args)...);
}

} // namespace kagami

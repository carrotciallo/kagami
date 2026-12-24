// SPDX-License-Identifier: Apache-2.0
#pragma once

// Minimal thread-safe logging to stderr, and to a file if there is one (log_file.hpp). Not for
// per-frame hot paths: formatting allocates.

#include <cstdint>
#include <format>
#include <string_view>
#include <utility>

namespace kagami {

enum class LogLevel : std::uint8_t { Info, Warn, Error };

/// Messages of LogLevel::Error since the start.
[[nodiscard]] std::uint64_t loggedErrors() noexcept;

namespace detail {
void writeLog(LogLevel level, std::string_view message) noexcept;
} // namespace detail

template <typename... Args>
void logInfo(std::format_string<Args...> format, Args&&... args) {
    detail::writeLog(LogLevel::Info, std::format(format, std::forward<Args>(args)...));
}

template <typename... Args>
void logWarn(std::format_string<Args...> format, Args&&... args) {
    detail::writeLog(LogLevel::Warn, std::format(format, std::forward<Args>(args)...));
}

template <typename... Args>
void logError(std::format_string<Args...> format, Args&&... args) {
    detail::writeLog(LogLevel::Error, std::format(format, std::forward<Args>(args)...));
}

} // namespace kagami

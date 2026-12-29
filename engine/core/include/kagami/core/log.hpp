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

/// Hears every message from now on, on the thread that logs it. It must not log itself.
struct LogListener {
    void* context = nullptr;
    void (*hear)(void* context, LogLevel level, std::string_view message) = nullptr;
};
/// One at a time; an empty one ends it. After the return the last one hears nothing more.
void setLogListener(LogListener listener) noexcept;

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

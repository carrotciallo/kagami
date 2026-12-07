// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/log.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>

namespace kagami {

namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): process-wide logger state
std::atomic<LogLevel> gLogLevel{LogLevel::Info};
std::mutex gLogMutex;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

constexpr std::array<const char*, 5> kLevelNames{"trace", "debug", "info", "warn", "error"};

} // namespace

void setLogLevel(LogLevel level) noexcept {
    gLogLevel.store(level, std::memory_order_relaxed);
}

LogLevel logLevel() noexcept {
    return gLogLevel.load(std::memory_order_relaxed);
}

namespace detail {

void writeLog(LogLevel level, std::string_view message) noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    const std::scoped_lock lock(gLogMutex);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,cert-err33-c): best-effort stderr log output
    std::fprintf(stderr, "[%lld.%03lld] %-5s %.*s\n", static_cast<long long>(millis / 1000),
                 static_cast<long long>(millis % 1000),
                 kLevelNames.at(static_cast<std::size_t>(level)), static_cast<int>(message.size()),
                 message.data());
}

} // namespace detail

} // namespace kagami

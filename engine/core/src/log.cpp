// SPDX-License-Identifier: Apache-2.0
#include "log_output.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/log.hpp>
#include <kagami/core/log_file.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <initializer_list>
#include <mutex>
#include <string_view>

#ifdef _WIN32
#include <share.h>
#endif

namespace kagami {

namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): process-wide logger state
std::atomic<std::uint64_t> gLoggedErrors{0};
std::atomic<std::FILE*> gLogFile{nullptr}; ///< Stays open: any thread may log until the end.
std::mutex gLogMutex;
LogListener gLogListener; ///< Under gLogMutex.
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

constexpr std::array<const char*, 3> kLevelNames{"info", "warn", "error"};

} // namespace

std::uint64_t loggedErrors() noexcept {
    return gLoggedErrors.load(std::memory_order_relaxed);
}

void setLogListener(LogListener listener) noexcept {
    const std::scoped_lock lock(gLogMutex);
    gLogListener = listener;
}

Result<void> logToFile(const std::filesystem::path& path) {
#ifdef _WIN32
    std::FILE* file = _wfsopen(path.c_str(), L"wb", _SH_DENYWR);
#else
    std::FILE* file = std::fopen(path.c_str(), "wb"); // NOLINT(cppcoreguidelines-owning-memory)
#endif
    if (file == nullptr) {
        return makeError(ErrorCode::Io, std::format("cannot write the log to {}", path.string()));
    }
    std::FILE* expected = nullptr;
    const bool first = gLogFile.compare_exchange_strong(expected, file);
    KAGAMI_ASSERT(first, "the log has a file already");
    return {};
}

namespace detail {

void writeOutputs(std::initializer_list<std::string_view> texts) noexcept {
    std::FILE* file = gLogFile.load(std::memory_order_acquire);
    // NOLINTBEGIN(cert-err33-c): best effort, nobody is left to tell
    for (const std::string_view text : texts) {
        std::fwrite(text.data(), 1, text.size(), stderr);
        if (file != nullptr) {
            std::fwrite(text.data(), 1, text.size(), file);
        }
    }
    if (file != nullptr) {
        std::fflush(file);
    }
    // NOLINTEND(cert-err33-c)
}

void writeLog(LogLevel level, std::string_view message) noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    if (level == LogLevel::Error) {
        gLoggedErrors.fetch_add(1, std::memory_order_relaxed);
    }
    std::array<char, 48> head{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,cert-err33-c): it fits, and never throws
    std::snprintf(head.data(), head.size(), "[%lld.%03lld] %-5s ",
                  static_cast<long long>(millis / 1000), static_cast<long long>(millis % 1000),
                  kLevelNames.at(static_cast<std::size_t>(level)));
    const std::scoped_lock lock(gLogMutex);
    writeOutputs({head.data(), message, "\n"});
    if (gLogListener.hear != nullptr) {
        gLogListener.hear(gLogListener.context, level, message);
    }
}

} // namespace detail

} // namespace kagami

// SPDX-License-Identifier: Apache-2.0
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace kagami::platform {

namespace {

std::uint64_t processId() noexcept {
#ifdef _WIN32
    return static_cast<std::uint64_t>(_getpid());
#else
    return static_cast<std::uint64_t>(getpid());
#endif
}

/// Unique per process and call, so concurrent writers of one target never share a temporary.
std::filesystem::path temporaryPathFor(const std::filesystem::path& path) {
    static std::atomic<std::uint64_t> counter{0};
    std::filesystem::path temporary = path;
    temporary += ".tmp." + std::to_string(processId()) + "." +
                 std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
    return temporary;
}

#ifdef _WIN32
bool flushToDisk(const std::filesystem::path& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    const bool flushed = FlushFileBuffers(file) != FALSE;
    CloseHandle(file);
    return flushed;
}

/// The rename itself is on the disk when the call returns.
bool replaceOnDisk(const std::filesystem::path& from, const std::filesystem::path& to) {
    return MoveFileExW(from.c_str(), to.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}
#else
/// Works for files and directories. A file system that cannot sync a directory says EINVAL, and
/// has no better way to offer.
bool flushToDisk(const std::filesystem::path& path) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX open
    const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (file < 0) {
        return false;
    }
    const bool flushed = ::fsync(file) == 0 || errno == EINVAL;
    ::close(file);
    return flushed;
}

/// The name of a file is part of its directory, which has to reach the disk as well.
bool replaceOnDisk(const std::filesystem::path& from, const std::filesystem::path& to) {
    std::error_code error;
    std::filesystem::rename(from, to, error);
    const std::filesystem::path directory = to.parent_path();
    return !error && flushToDisk(directory.empty() ? "." : directory);
}
#endif

} // namespace

std::uint64_t monotonicNanoseconds() noexcept {
    // steady_clock is CLOCK_MONOTONIC on Linux (libstdc++/libc++) and QueryPerformanceCounter
    // on MSVC; both are the clocks the window backends timestamp against.
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

Result<std::vector<std::byte>> readFile(const std::filesystem::path& path) {
    std::error_code statusError;
    const auto status = std::filesystem::status(path, statusError);
    if (status.type() == std::filesystem::file_type::not_found) {
        return makeError(ErrorCode::NotFound, "no such file: " + path.string());
    }
    if (status.type() == std::filesystem::file_type::directory) {
        return makeError(ErrorCode::InvalidArgument, "is a directory: " + path.string());
    }
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        return makeError(ErrorCode::Io, "cannot open " + path.string());
    }
    const std::streamoff size = stream.tellg();
    if (size < 0) {
        return makeError(ErrorCode::Io, "cannot size " + path.string());
    }
    std::vector<std::byte> data(static_cast<std::size_t>(size));
    stream.seekg(0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): iostream byte I/O
    if (!stream.read(reinterpret_cast<char*>(data.data()), size)) {
        return makeError(ErrorCode::Io, "cannot read " + path.string());
    }
    return data;
}

Result<void> writeFileAtomic(const std::filesystem::path& path, std::span<const std::byte> data,
                             Durability durability) {
    const std::filesystem::path temporary = temporaryPathFor(path);
    std::error_code error;
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream) {
            return makeError(ErrorCode::Io, "cannot create " + temporary.string());
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): iostream byte I/O
        stream.write(reinterpret_cast<const char*>(data.data()),
                     static_cast<std::streamsize>(data.size()));
        stream.close();
        if (!stream) {
            std::filesystem::remove(temporary, error);
            return makeError(ErrorCode::Io, "cannot write " + temporary.string());
        }
    }
    bool replaced = false;
    switch (durability) {
    case Durability::Process:
        std::filesystem::rename(temporary, path, error);
        replaced = !error;
        break;
    case Durability::Disk:
        replaced = flushToDisk(temporary) && replaceOnDisk(temporary, path);
        break;
    }
    if (!replaced) {
        std::filesystem::remove(temporary, error);
        return makeError(ErrorCode::Io, "cannot replace " + path.string());
    }
    return {};
}

std::string userLocale() {
#ifdef _WIN32
    std::array<wchar_t, LOCALE_NAME_MAX_LENGTH> name{};
    const int length = GetUserDefaultLocaleName(name.data(), static_cast<int>(name.size()));
    std::string out;
    for (int i = 0; i + 1 < length; ++i) {
        out += static_cast<char>(name.at(static_cast<std::size_t>(i))); // Always ASCII.
    }
    return out;
#else
    for (const char* variable : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing in the engine changes the environment
        const char* value = std::getenv(variable);
        if (value == nullptr || *value == '\0') {
            continue;
        }
        // language_TERRITORY.codeset@modifier
        std::string locale(value);
        locale.resize(std::min(locale.find_first_of(".@"), locale.size()));
        std::ranges::replace(locale, '_', '-');
        return locale == "C" || locale == "POSIX" ? std::string{} : locale;
    }
    return {};
#endif
}

void attachParentConsole() noexcept {
#ifdef _WIN32
    // A caller that redirects stderr hands it over without a console.
    if (GetStdHandle(STD_ERROR_HANDLE) == nullptr && AttachConsole(ATTACH_PARENT_PROCESS) != 0) {
        std::FILE* reopened = nullptr;
        (void)freopen_s(&reopened, "CONOUT$", "w",
                        stderr); // Without it, only the log has the text.
    }
#endif
}

} // namespace kagami::platform

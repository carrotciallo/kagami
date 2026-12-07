// SPDX-License-Identifier: Apache-2.0
#include <kagami/platform/system.hpp>

#include <atomic>
#include <chrono>
#include <fstream>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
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

Result<void> writeFileAtomic(const std::filesystem::path& path, std::span<const std::byte> data) {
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
    std::filesystem::rename(temporary, path, error);
    if (error) {
        std::filesystem::remove(temporary, error);
        return makeError(ErrorCode::Io, "cannot replace " + path.string());
    }
    return {};
}

} // namespace kagami::platform

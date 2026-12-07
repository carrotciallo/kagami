// SPDX-License-Identifier: Apache-2.0
#include <kagami/platform/system.hpp>

#include <chrono>
#include <fstream>
#include <string>
#include <system_error>

namespace kagami::platform {

std::uint64_t monotonicNanoseconds() noexcept {
    // steady_clock is CLOCK_MONOTONIC on Linux (libstdc++/libc++) and QueryPerformanceCounter
    // on MSVC; both are the clocks the window backends timestamp against.
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

Result<std::vector<std::byte>> readFile(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        return makeError(ErrorCode::NotFound, "cannot open " + path.string());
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
    std::filesystem::path temporary = path;
    temporary += ".tmp";
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream) {
            return makeError(ErrorCode::Io, "cannot create " + temporary.string());
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): iostream byte I/O
        stream.write(reinterpret_cast<const char*>(data.data()),
                     static_cast<std::streamsize>(data.size()));
        stream.flush();
        if (!stream) {
            return makeError(ErrorCode::Io, "cannot write " + temporary.string());
        }
    }
    std::error_code error;
    std::filesystem::rename(temporary, path, error);
    if (error) {
        std::filesystem::remove(temporary, error);
        return makeError(ErrorCode::Io, "cannot replace " + path.string());
    }
    return {};
}

} // namespace kagami::platform

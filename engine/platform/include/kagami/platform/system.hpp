// SPDX-License-Identifier: Apache-2.0
#pragma once

// Monotonic time, whole-file I/O and the console.

#include <kagami/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace kagami::platform {

/// Nanoseconds on the OS monotonic clock (CLOCK_MONOTONIC / QueryPerformanceCounter). This is
/// the time base of every WindowEvent timestamp.
[[nodiscard]] std::uint64_t monotonicNanoseconds() noexcept;

[[nodiscard]] Result<std::vector<std::byte>> readFile(const std::filesystem::path& path);

enum class Durability : std::uint8_t {
    Process, ///< Survives the end of the process; what can be made again needs no more.
    Disk,    ///< On the disk before the call returns: a power cut leaves the old or the new file.
};

/// Writes `data` to a temporary file next to `path` and renames it over `path`, so readers
/// never observe a partially written file.
[[nodiscard]] Result<void> writeFileAtomic(const std::filesystem::path& path,
                                           std::span<const std::byte> data,
                                           Durability durability = Durability::Process);

/// The language the user reads, as BCP 47 (`zh-CN`). Empty when the system does not say.
[[nodiscard]] std::string userLocale();

/// A Windows program without a console of its own writes stderr to that of its caller, if there is
/// one. Nothing on other systems.
void attachParentConsole() noexcept;

} // namespace kagami::platform

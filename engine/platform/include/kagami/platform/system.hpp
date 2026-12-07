// SPDX-License-Identifier: Apache-2.0
#pragma once

// Monotonic time and whole-file I/O.

#include <kagami/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace kagami::platform {

/// Nanoseconds on the OS monotonic clock (CLOCK_MONOTONIC / QueryPerformanceCounter). This is
/// the time base of every WindowEvent timestamp.
[[nodiscard]] std::uint64_t monotonicNanoseconds() noexcept;

[[nodiscard]] Result<std::vector<std::byte>> readFile(const std::filesystem::path& path);

/// Writes `data` to a temporary file next to `path` and renames it over `path`, so readers
/// never observe a partially written file.
[[nodiscard]] Result<void> writeFileAtomic(const std::filesystem::path& path,
                                           std::span<const std::byte> data);

} // namespace kagami::platform

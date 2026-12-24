// SPDX-License-Identifier: Apache-2.0
#pragma once

// Where a program lies, and where it may keep files for its user (docs/shipping.md §2).

#include <kagami/core/error.hpp>

#include <filesystem>
#include <string_view>

namespace kagami::platform {

/// The directory of the running program, whatever the working directory is.
[[nodiscard]] Result<std::filesystem::path> executableDirectory();

struct UserDirectories {
    std::filesystem::path config; ///< Settings.
    std::filesystem::path data;   ///< What cannot be made again: saves.
    std::filesystem::path cache;  ///< What can: pipelines, the log.
};

/// The directories of the program `id` (reverse DNS, as in `dev.kagami.diorama`) for the current
/// user, created if missing. With a `root` they lie below it instead, for tests and tools.
[[nodiscard]] Result<UserDirectories> userDirectories(std::string_view id,
                                                      const std::filesystem::path& root = {});

} // namespace kagami::platform

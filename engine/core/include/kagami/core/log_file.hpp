// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/error.hpp>

#include <filesystem>

namespace kagami {

/// From now on the log and failed assertions go to the file `path` too, which this empties. Once
/// per program.
[[nodiscard]] Result<void> logToFile(const std::filesystem::path& path);

} // namespace kagami

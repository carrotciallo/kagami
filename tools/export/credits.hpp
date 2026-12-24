// SPDX-License-Identifier: Apache-2.0
#pragma once

// Credits of the assets in a package, from assets/licenses.json (docs/shipping.md §8).

#include <kagami/core/error.hpp>

#include <filesystem>
#include <span>
#include <string>

namespace kagami::exporter {

/// CREDITS.txt for `files`: an entry with author, source, license and changes for all that come
/// from the same work, and the license texts that have to go with them. `licenses` is a
/// licenses.json, whose paths start at its directory. Fails for a file without an entry.
[[nodiscard]] Result<std::string> creditsOf(std::span<const std::filesystem::path> files,
                                            const std::filesystem::path& licenses);

} // namespace kagami::exporter

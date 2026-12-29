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
/// list of licenses.json files, whose paths start at their directories. Fails for a file without an
/// entry, unless it lies below `own`, a directory with works of the authors of the game only.
[[nodiscard]] Result<std::string> creditsOf(std::span<const std::filesystem::path> files,
                                            std::span<const std::filesystem::path> licenses,
                                            const std::filesystem::path& own = {});

} // namespace kagami::exporter

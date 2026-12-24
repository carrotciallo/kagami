// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "cooker.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <cstddef>
#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::cooker {

/// Collects the artifacts of one source.
struct Output {
    const CookOptions* options = nullptr;
    CookStats* stats = nullptr;
    CookRecord record;

    std::string_view name; ///< Of the source; sub-assets append "/<sub-path>".

    /// Stores `bytes` as `<out>/data/<hash>.<ext>` unless that file exists and records it.
    [[nodiscard]] Result<void> add(const Guid& guid, std::string_view subPath,
                                   runtime::cooked::AssetType type,
                                   std::span<const std::byte> bytes,
                                   std::vector<Guid> dependencies = {});
};

/// Leaves a file with these contents untouched.
[[nodiscard]] Result<void> writeIfChanged(const std::filesystem::path& path,
                                          std::span<const std::byte> bytes);

} // namespace kagami::cooker

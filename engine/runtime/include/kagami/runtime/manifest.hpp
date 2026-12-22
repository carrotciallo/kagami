// SPDX-License-Identifier: Apache-2.0
#pragma once

// Cooked asset manifest (docs/data_model.md §4): GUID -> artifact path, type, content hash and
// dependencies. Runtime asset lookup goes only through it, so a Phase 10b bundle is a filtered
// manifest plus the files it names.

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/runtime/cooked.hpp>

#include <cstddef>
#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::runtime {

struct Manifest {
    std::vector<cooked::ManifestEntry> entries; ///< Sorted by guid, unique.
    std::vector<Guid> dependencies;             ///< Ranges named by the entries.

    [[nodiscard]] const cooked::ManifestEntry* find(const Guid& guid) const noexcept;
    [[nodiscard]] std::span<const Guid> dependenciesOf(const cooked::ManifestEntry& entry) const;
    /// First entry with this debug name (names are not unique across directories).
    [[nodiscard]] const cooked::ManifestEntry* findByName(std::string_view name) const noexcept;
    [[nodiscard]] static std::string_view pathOf(const cooked::ManifestEntry& entry) noexcept;
    [[nodiscard]] static std::string_view nameOf(const cooked::ManifestEntry& entry) noexcept;
    [[nodiscard]] static Hash128 hashOf(const cooked::ManifestEntry& entry) noexcept;
};

[[nodiscard]] std::vector<std::byte> writeManifest(const Manifest& manifest);
/// Validates order, uniqueness, dependency ranges and paths (relative, no "..").
[[nodiscard]] Result<Manifest> readManifest(std::span<const std::byte> bytes);

/// The bytes of `entry` below `directory`; fails unless it has the type `type` and the size and
/// hash of its entry.
[[nodiscard]] Result<std::vector<std::byte>> readArtifact(const std::filesystem::path& directory,
                                                          const cooked::ManifestEntry& entry,
                                                          cooked::AssetType type);

} // namespace kagami::runtime

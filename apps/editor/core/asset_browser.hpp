// SPDX-License-Identifier: Apache-2.0
#pragma once

// Source asset browser, importer, metadata editor, reference search/replace and thumbnail cache
// keying (RFC 0006 §3.5, §4 ED2).

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/hash.hpp>

#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

struct SourceAsset {
    std::filesystem::path sourcePath;
    std::filesystem::path metaPath;
    std::string relativePath; ///< Of the source, or of where it would stand beside its meta.
    std::string kind;
    Guid guid;
    std::string error; ///< Why it cannot be used, or empty.
};

struct AssetUse {
    std::filesystem::path file;
    std::string context;
};

/// Classifies a source asset path into a human-readable kind string.
[[nodiscard]] std::string_view assetKindOf(const std::filesystem::path& path);

/// Scans `sourceRoot` recursively for source assets described by `*.meta.json`, as the cooker does.
/// A meta may name a file that lies in one of `searchPaths`.
[[nodiscard]] std::vector<SourceAsset>
scanSourceAssets(const std::filesystem::path& sourceRoot,
                 std::span<const std::filesystem::path> searchPaths = {});

/// Copies `externalFile` into `sourceRoot / targetSubdir` and writes its `.meta.json` sidecar
/// with a fresh random GUID. Never overwrites existing files silently.
[[nodiscard]] Result<SourceAsset> importFile(const std::filesystem::path& sourceRoot,
                                             const std::filesystem::path& externalFile,
                                             const std::filesystem::path& targetSubdir = {});

/// Writes a new source with this text, and its meta with a fresh GUID. `name` is its path below
/// `sourceRoot`, with the ending of its kind. Fails if there is one already.
[[nodiscard]] Result<SourceAsset> createSource(const std::filesystem::path& sourceRoot,
                                               const std::filesystem::path& name,
                                               std::string_view text);

/// Finds every reference to `guid` in source files beneath `sourceRoot`.
[[nodiscard]] std::vector<AssetUse> findUses(const std::filesystem::path& sourceRoot,
                                             const Guid& guid);

/// Finds GUID references in source files beneath `sourceRoot` that do not match any known asset.
[[nodiscard]] std::vector<AssetUse> findMissingReferences(const std::filesystem::path& sourceRoot);

/// Replaces all references to `oldGuid` with `newGuid` across source files beneath `sourceRoot`
/// (excluding `.meta.json` identity definitions). Returns the number of replacements written.
[[nodiscard]] Result<std::size_t> replaceGuidReferences(const std::filesystem::path& sourceRoot,
                                                        const Guid& oldGuid, const Guid& newGuid);

/// Where the thumbnail of an asset with this content lies, outside of the project.
[[nodiscard]] std::filesystem::path thumbnailCachePath(const std::filesystem::path& cacheDir,
                                                       const Guid& guid, Hash128 content);

} // namespace kagami::editor

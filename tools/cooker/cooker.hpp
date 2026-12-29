// SPDX-License-Identifier: Apache-2.0
#pragma once

// The offline cooker (docs/data_model.md §4). Every `<file>.meta.json` under the source root
// names one asset: its GUID, optionally a `source` file found through the search paths (for
// content too large to commit), and import settings. Cooking hashes each source and its meta,
// re-cooks only changed ones, stores artifacts content-addressed under `<out>/data/`, and
// rewrites `<out>/manifest.bin` and `<out>/cookdb.bin` atomically.

#include "cook_texture.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/runtime/manifest.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::cooker {

/// Bump when cooking output changes for unchanged inputs (invalidates every cache entry).
inline constexpr std::uint32_t kCookerVersion = 9; // 9: standalone materials and prefab expansion.

struct CookOptions {
    std::filesystem::path sourceRoot;
    std::filesystem::path outDir;
    std::vector<std::filesystem::path> searchPaths; ///< For meta `source` entries.
    JobSystem* jobs = nullptr;                      ///< Null cooks serially.
    bool deferGarbageCollection = false;            ///< Keep old artifacts for concurrent readers.
    /// Cache hits also hash their artifacts, catching same-length damage; otherwise a hit checks
    /// each artifact's size only.
    bool verifyArtifacts = false;
};

/// A source that failed to cook; its previous output is kept.
struct CookFailure {
    std::string meta; ///< Relative to the source root.
    std::string message;
};

struct CookStats {
    std::uint32_t hits = 0;    ///< Sources whose cache key was unchanged.
    std::uint32_t misses = 0;  ///< Sources cooked this run.
    std::uint32_t removed = 0; ///< Sources gone since the last run.
    std::uint32_t failed = 0;  ///< Sources that failed to cook (their previous output is kept).
    std::uint32_t written = 0; ///< Artifact files written (content-addressed, new content only).
    std::vector<CookFailure> failures; ///< One for each of `failed`.
};

/// What one source produced; persisted in cookdb.bin.
struct CookRecord {
    Hash128 key;
    std::string file; ///< The source file, for the credits of a package.
    std::vector<runtime::cooked::ManifestEntry> entries;
    std::vector<std::vector<Guid>> dependencies; ///< Parallel to `entries`.
};

class Cooker {
public:
    /// Loads `<out>/cookdb.bin` when present (a missing or stale database cooks everything).
    [[nodiscard]] static Result<Cooker> open(CookOptions options);

    /// Cooks every asset under the source root and publishes the manifest.
    [[nodiscard]] Result<CookStats> cookAll();

    [[nodiscard]] const CookOptions& options() const noexcept { return options_; }

private:
    explicit Cooker(CookOptions options) : options_(std::move(options)) {}

    CookOptions options_;
    std::map<std::string, CookRecord> records_; ///< By meta path relative to the source root.
};

/// The source file of every asset in `<out>/cookdb.bin`.
[[nodiscard]] Result<std::map<Guid, std::filesystem::path>>
sourceFiles(const std::filesystem::path& outDir);

/// Removes the artifacts that `<out>/manifest.bin` does not name, for who deferred that. Nobody may
/// read an older manifest then.
void collectGarbage(const std::filesystem::path& outDir);

// --- Internals shared by the cooker translation units -------------------------------------

/// One source asset with its parsed `.meta.json` sidecar.
struct Source {
    Guid guid;
    std::string name;           ///< File stem of the meta (the debug name of its artifacts).
    std::filesystem::path path; ///< The resolved source file.
    TextureRole role = TextureRole::Color; ///< Textures only.
    bool environment = false;              ///< An HDR texture that lights a scene.
    std::vector<std::byte> bytes;
    std::vector<std::byte> meta; ///< The meta's bytes, for settings read only by some kinds.
    Hash128 key; ///< Cache key over the cooker version, the meta and the source bytes.
};

/// Reads `metaPath` (`<name>.meta.json`) and the source it names.
[[nodiscard]] Result<Source> loadSource(const CookOptions& options,
                                        const std::filesystem::path& metaPath);
/// Cooks one source into artifacts under the output directory.
[[nodiscard]] Result<CookRecord> cookSource(const CookOptions& options, const Source& source,
                                            CookStats& stats,
                                            const runtime::PrefabResolver& prefabs = {});

} // namespace kagami::cooker

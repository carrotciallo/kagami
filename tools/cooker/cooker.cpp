// SPDX-License-Identifier: Apache-2.0
// Incremental cooking driver: cache lookups, the cook database, manifest publication and
// garbage collection of unreferenced artifacts.

#include "cooker.hpp"

#include "cook_navigation.hpp"
#include "json_members.hpp"
#include "output.hpp"
#include "stress7b.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <algorithm>
#include <format>
#include <set>
#include <system_error>
#include <utility>

namespace kagami::cooker {
namespace {

constexpr std::uint32_t kCookDbMagic = 0x3244434B; // "KCD2": with source files.
constexpr std::string_view kMetaSuffix = ".meta.json";

[[nodiscard]] Result<std::vector<std::string>> findMetas(const std::filesystem::path& root) {
    std::vector<std::string> metas;
    std::error_code error;
    auto it = std::filesystem::recursive_directory_iterator(root, error);
    if (error) {
        return makeError(ErrorCode::Io,
                         std::format("cannot scan {}: {}", root.string(), error.message()));
    }
    for (; it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
        if (error) {
            return makeError(ErrorCode::Io,
                             std::format("cannot scan {}: {}", root.string(), error.message()));
        }
        const std::string name = it->path().filename().string();
        if (it->is_regular_file(error) && name.ends_with(kMetaSuffix)) {
            metas.push_back(it->path().lexically_relative(root).generic_string());
        }
        if (error) {
            return makeError(ErrorCode::Io, std::format("cannot inspect {}: {}",
                                                        it->path().string(), error.message()));
        }
    }
    if (error) {
        return makeError(ErrorCode::Io,
                         std::format("cannot scan {}: {}", root.string(), error.message()));
    }
    std::ranges::sort(metas);
    return metas;
}

/// Whether every artifact of `record` is on disk with its manifest size, and with its manifest
/// hash when `verify` is set. A damaged artifact makes the source cook again.
[[nodiscard]] Result<bool> artifactsIntact(const std::filesystem::path& outDir,
                                           const CookRecord& record, bool verify) {
    for (const runtime::cooked::ManifestEntry& entry : record.entries) {
        const std::filesystem::path path = outDir / runtime::Manifest::pathOf(entry);
        std::error_code error;
        const std::uintmax_t size = std::filesystem::file_size(path, error);
        if (error == std::errc::no_such_file_or_directory) {
            return false;
        }
        if (error) {
            return makeError(ErrorCode::Io,
                             std::format("cannot inspect {}: {}", path.string(), error.message()));
        }
        if (size != entry.size) {
            return false;
        }
        if (!verify) {
            continue;
        }
        auto bytes = platform::readFile(path);
        if (!bytes) {
            return std::unexpected(bytes.error());
        }
        if (hash128(*bytes) != Hash128{entry.contentHash[0], entry.contentHash[1]}) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] Result<runtime::Manifest>
buildManifest(const std::map<std::string, CookRecord>& records) {
    struct Item {
        const runtime::cooked::ManifestEntry* entry;
        const std::vector<Guid>* dependencies;
        const std::string* source;
    };
    std::vector<Item> items;
    for (const auto& [source, record] : records) {
        for (std::size_t i = 0; i < record.entries.size(); ++i) {
            items.push_back({&record.entries[i], &record.dependencies[i], &source});
        }
    }
    std::ranges::sort(items, {}, [](const Item& item) { return item.entry->guid; });
    runtime::Manifest manifest;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0 && items[i].entry->guid == items[i - 1].entry->guid) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("GUID {} is produced by both {} and {}",
                                         toString(items[i].entry->guid), *items[i - 1].source,
                                         *items[i].source));
        }
        runtime::cooked::ManifestEntry entry = *items[i].entry;
        entry.dependencyOffset = static_cast<std::uint32_t>(manifest.dependencies.size());
        entry.dependencyCount = static_cast<std::uint32_t>(items[i].dependencies->size());
        manifest.dependencies.insert(manifest.dependencies.end(), items[i].dependencies->begin(),
                                     items[i].dependencies->end());
        manifest.entries.push_back(entry);
    }
    return manifest;
}

/// Removes artifacts in `<out>/data` that the manifest no longer references.
void removeUnnamed(const std::filesystem::path& outDir, const runtime::Manifest& manifest) {
    std::set<std::string, std::less<>> live;
    for (const runtime::cooked::ManifestEntry& entry : manifest.entries) {
        live.emplace(runtime::Manifest::pathOf(entry));
    }
    std::vector<std::filesystem::path> dead;
    std::error_code error;
    for (auto it = std::filesystem::directory_iterator(outDir / "data", error);
         !error && it != std::filesystem::directory_iterator(); it.increment(error)) {
        if (!live.contains("data/" + it->path().filename().string())) {
            dead.push_back(it->path());
        }
    }
    for (const std::filesystem::path& path : dead) {
        std::filesystem::remove(path, error);
    }
}

[[nodiscard]] std::vector<std::byte> writeCookDb(const std::map<std::string, CookRecord>& records) {
    BinaryWriter out;
    out.u32(kCookDbMagic);
    out.u32(kCookerVersion);
    out.u32(runtime::cooked::kSchemaVersion);
    out.u32(runtime::kSchemaVersion);
    out.u32(static_cast<std::uint32_t>(records.size()));
    for (const auto& [source, record] : records) {
        out.string(source);
        out.hash128(record.key);
        out.string(record.file);
        out.u32(static_cast<std::uint32_t>(record.entries.size()));
        for (std::size_t i = 0; i < record.entries.size(); ++i) {
            runtime::cooked::write(out, record.entries[i]);
            out.u32(static_cast<std::uint32_t>(record.dependencies[i].size()));
            for (const Guid& guid : record.dependencies[i]) {
                out.guid(guid);
            }
        }
    }
    return out.take();
}

/// An unreadable or older database yields an empty map.
[[nodiscard]] std::map<std::string, CookRecord> readCookDb(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    if (in.u32() != kCookDbMagic || in.u32() != kCookerVersion ||
        in.u32() != runtime::cooked::kSchemaVersion || in.u32() != runtime::kSchemaVersion) {
        return {};
    }
    std::map<std::string, CookRecord> records;
    const std::uint32_t count = in.u32();
    for (std::uint32_t r = 0; r < count && in.ok(); ++r) {
        std::string source(in.string());
        CookRecord record;
        record.key = in.hash128();
        record.file = in.string();
        const std::uint32_t entries = in.u32();
        for (std::uint32_t e = 0; e < entries && in.ok(); ++e) {
            runtime::cooked::ManifestEntry entry;
            runtime::cooked::read(in, entry);
            const std::uint32_t dependencyCount = in.u32();
            if (dependencyCount > in.remaining() / 16) {
                return {};
            }
            std::vector<Guid> dependencies(dependencyCount);
            for (Guid& guid : dependencies) {
                guid = in.guid();
            }
            record.entries.push_back(entry);
            record.dependencies.push_back(std::move(dependencies));
        }
        records.emplace(std::move(source), std::move(record));
    }
    return in.ok() && in.remaining() == 0 ? records : std::map<std::string, CookRecord>{};
}

[[nodiscard]] Result<CookRecord> cookRecipe(const CookOptions& options, const Source& source,
                                            CookStats& stats,
                                            const runtime::PrefabResolver& prefabs) {
    if (source.path.filename().string().ends_with(".stress7b.json")) {
        return cookStress7b(options, source, stats);
    }
    return cookSource(options, source, stats, prefabs);
}

/// Mixes transitive prefab source keys into a scene's cache key so editing any prefab re-cooks
/// every scene that instantiates it. Scenes without `"prefabs"` keep their original key.
[[nodiscard]] Hash128 sceneCacheKey(const Source& source,
                                    const std::map<Guid, const Source*>& sceneSources) {
    const auto rootMeta = runtime::parseSceneMetadata(asText(source.bytes));
    if (!rootMeta || rootMeta->prefabs.empty()) {
        return source.key;
    }
    std::set<Guid> visited;
    std::vector<Guid> queue;
    for (const runtime::PrefabInstance& inst : rootMeta->prefabs) {
        if (visited.insert(inst.prefab).second) {
            queue.push_back(inst.prefab);
        }
    }
    while (!queue.empty()) {
        const Guid guid = queue.back();
        queue.pop_back();
        const auto it = sceneSources.find(guid);
        if (it == sceneSources.end()) {
            continue;
        }
        const auto nested = runtime::parseSceneMetadata(asText(it->second->bytes));
        if (!nested) {
            continue;
        }
        for (const runtime::PrefabInstance& inst : nested->prefabs) {
            if (visited.insert(inst.prefab).second) {
                queue.push_back(inst.prefab);
            }
        }
    }
    BinaryWriter keyed;
    keyed.hash128(source.key);
    for (const Guid& guid : visited) {
        keyed.guid(guid);
        const auto it = sceneSources.find(guid);
        keyed.hash128(it != sceneSources.end() ? it->second->key : Hash128{});
    }
    return hash128(keyed.view());
}

} // namespace

Result<Cooker> Cooker::open(CookOptions options) {
    std::error_code error;
    std::filesystem::create_directories(options.outDir / "data", error);
    if (error) {
        return makeError(ErrorCode::Io, std::format("cannot create {}: {}", options.outDir.string(),
                                                    error.message()));
    }
    Cooker cooker(std::move(options));
    if (auto db = platform::readFile(cooker.options_.outDir / "cookdb.bin"); db) {
        cooker.records_ = readCookDb(*db);
    }
    return cooker;
}

namespace {

struct LoadedSource {
    std::string meta;
    Result<Source> source;
};

[[nodiscard]] std::vector<LoadedSource>
loadSourcesWithPrefabKeys(const CookOptions& options, const std::vector<std::string>& metas,
                          std::map<Guid, const Source*>& sceneSources) {
    std::vector<LoadedSource> loaded;
    loaded.reserve(metas.size());
    for (const std::string& meta : metas) {
        loaded.push_back({.meta = meta, .source = loadSource(options, options.sourceRoot / meta)});
    }
    for (const LoadedSource& item : loaded) {
        if (item.source && item.source->path.filename().string().ends_with(".scene.json")) {
            sceneSources.emplace(item.source->guid, &*item.source);
        }
    }
    std::vector<Hash128> effectiveKeys(loaded.size());
    for (std::size_t i = 0; i < loaded.size(); ++i) {
        if (!loaded[i].source) {
            continue;
        }
        effectiveKeys[i] = loaded[i].source->path.filename().string().ends_with(".scene.json")
                               ? sceneCacheKey(*loaded[i].source, sceneSources)
                               : loaded[i].source->key;
    }
    for (std::size_t i = 0; i < loaded.size(); ++i) {
        if (loaded[i].source) {
            loaded[i].source->key = effectiveKeys[i];
        }
    }
    return loaded;
}

[[nodiscard]] Result<void> processLoadedSource(const CookOptions& options,
                                               const std::map<std::string, CookRecord>& records,
                                               const runtime::PrefabResolver& prefabs,
                                               LoadedSource& item, CookStats& stats,
                                               std::map<std::string, CookRecord>& next) {
    const std::string& meta = item.meta;
    const auto previous = records.find(meta);
    const auto keepPrevious = [&](const Error& error) {
        ++stats.failed;
        stats.failures.push_back({.meta = meta, .message = error.message});
        if (previous != records.end()) {
            next.emplace(meta, previous->second);
        }
    };
    if (!item.source) {
        logError("cook {}: {}", meta, item.source.error().message);
        keepPrevious(item.source.error());
        return {};
    }
    if (previous != records.end() && previous->second.key == item.source->key) {
        const auto exists =
            artifactsIntact(options.outDir, previous->second, options.verifyArtifacts);
        if (!exists) {
            return std::unexpected(exists.error());
        }
        if (*exists) {
            ++stats.hits;
            next.emplace(meta, previous->second).first->second.file =
                item.source->path.generic_string();
            return {};
        }
    }
    auto record = cookRecipe(options, *item.source, stats, prefabs);
    if (!record) {
        logError("cook {}", record.error().message);
        keepPrevious(record.error());
        return {};
    }
    ++stats.misses;
    record->file = item.source->path.generic_string();
    next.emplace(meta, std::move(*record));
    return {};
}

} // namespace

Result<CookStats> Cooker::cookAll() {
    CookStats stats;
    std::map<std::string, CookRecord> next;
    const auto metas = findMetas(options_.sourceRoot);
    if (!metas) {
        return std::unexpected(metas.error());
    }
    std::map<Guid, const Source*> sceneSources;
    std::vector<LoadedSource> loaded = loadSourcesWithPrefabKeys(options_, *metas, sceneSources);
    const runtime::PrefabResolver prefabs =
        [&sceneSources](const Guid& guid) -> Result<std::string> {
        const auto it = sceneSources.find(guid);
        if (it == sceneSources.end()) {
            return makeError(ErrorCode::NotFound,
                             "prefab scene not found in source tree: " + toString(guid));
        }
        return std::string(asText(it->second->bytes));
    };
    for (LoadedSource& item : loaded) {
        if (auto ok = processLoadedSource(options_, records_, prefabs, item, stats, next); !ok) {
            return std::unexpected(ok.error());
        }
    }
    stats.removed = static_cast<std::uint32_t>(std::ranges::count_if(
        records_, [&next](const auto& item) { return !next.contains(item.first); }));

    auto manifest = buildManifest(next);
    if (!manifest) {
        return std::unexpected(manifest.error());
    }
    if (auto written =
            writeIfChanged(options_.outDir / "manifest.bin", runtime::writeManifest(*manifest));
        !written) {
        return std::unexpected(written.error());
    }
    const bool changed = stats.misses + stats.removed != 0;
    if (auto cooked = cookNavigation(options_, *manifest, changed); !cooked) {
        return std::unexpected(cooked.error());
    }
    if (auto written = platform::writeFileAtomic(options_.outDir / "cookdb.bin", writeCookDb(next));
        !written) {
        return std::unexpected(written.error());
    }
    records_ = std::move(next);
    if (!options_.deferGarbageCollection) {
        removeUnnamed(options_.outDir, *manifest);
    }
    return stats;
}

Result<std::map<Guid, std::filesystem::path>> sourceFiles(const std::filesystem::path& outDir) {
    return platform::readFile(outDir / "cookdb.bin")
        .transform([](const std::vector<std::byte>& bytes) {
            std::map<Guid, std::filesystem::path> files;
            for (const auto& [meta, record] : readCookDb(bytes)) {
                for (const runtime::cooked::ManifestEntry& entry : record.entries) {
                    files.emplace(entry.guid, record.file);
                }
            }
            return files;
        });
}

void collectGarbage(const std::filesystem::path& outDir) {
    // Without a manifest that can be read, nothing says what is in use.
    if (const auto bytes = platform::readFile(outDir / "manifest.bin"); bytes) {
        if (const auto manifest = runtime::readManifest(*bytes); manifest) {
            removeUnnamed(outDir, *manifest);
        }
    }
}

} // namespace kagami::cooker

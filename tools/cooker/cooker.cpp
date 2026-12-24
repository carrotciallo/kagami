// SPDX-License-Identifier: Apache-2.0
// Incremental cooking driver: cache lookups, the cook database, manifest publication and
// garbage collection of unreferenced artifacts.

#include "cooker.hpp"

#include "cook_navigation.hpp"
#include "output.hpp"
#include "stress7b.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/components.hpp>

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
void collectGarbage(const std::filesystem::path& outDir, const runtime::Manifest& manifest) {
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
        out.u64(record.key.high);
        out.u64(record.key.low);
        out.string(record.file);
        out.u32(static_cast<std::uint32_t>(record.entries.size()));
        for (std::size_t i = 0; i < record.entries.size(); ++i) {
            runtime::cooked::write(out, record.entries[i]);
            out.u32(static_cast<std::uint32_t>(record.dependencies[i].size()));
            for (const Guid& guid : record.dependencies[i]) {
                out.u64(guid.high);
                out.u64(guid.low);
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
        record.key.high = in.u64();
        record.key.low = in.u64();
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
                guid.high = in.u64();
                guid.low = in.u64();
            }
            record.entries.push_back(entry);
            record.dependencies.push_back(std::move(dependencies));
        }
        records.emplace(std::move(source), std::move(record));
    }
    return in.ok() && in.remaining() == 0 ? records : std::map<std::string, CookRecord>{};
}

[[nodiscard]] Result<CookRecord> cookRecipe(const CookOptions& options, const Source& source,
                                            CookStats& stats) {
    if (source.path.filename().string().ends_with(".stress7b.json")) {
        return cookStress7b(options, source, stats);
    }
    return cookSource(options, source, stats);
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

Result<CookStats> Cooker::cookAll() {
    CookStats stats;
    std::map<std::string, CookRecord> next;
    const auto metas = findMetas(options_.sourceRoot);
    if (!metas) {
        return std::unexpected(metas.error());
    }
    for (const std::string& meta : *metas) {
        const auto previous = records_.find(meta);
        const auto keepPrevious = [&] {
            ++stats.failed;
            if (previous != records_.end()) {
                next.emplace(meta, previous->second);
            }
        };
        auto source = loadSource(options_, options_.sourceRoot / meta);
        if (!source) {
            logError("cook {}: {}", meta, source.error().message);
            keepPrevious();
            continue;
        }
        if (previous != records_.end() && previous->second.key == source->key) {
            const auto exists =
                artifactsIntact(options_.outDir, previous->second, options_.verifyArtifacts);
            if (!exists) {
                return std::unexpected(exists.error());
            }
            if (*exists) {
                ++stats.hits;
                next.emplace(meta, previous->second).first->second.file =
                    source->path.generic_string();
                continue;
            }
        }
        auto record = cookRecipe(options_, *source, stats);
        if (!record) {
            logError("cook {}", record.error().message);
            keepPrevious();
            continue;
        }
        ++stats.misses;
        record->file = source->path.generic_string();
        next.emplace(meta, std::move(*record));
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
    if (auto written = platform::writeFileAtomic(options_.outDir / "cookdb.bin", writeCookDb(next));
        !written) {
        return std::unexpected(written.error());
    }
    records_ = std::move(next);
    const bool changed = stats.misses + stats.removed != 0;
    if (auto cooked = cookNavigation(options_, *manifest, changed); !cooked) {
        return std::unexpected(cooked.error());
    }
    if (!options_.deferGarbageCollection) {
        collectGarbage(options_.outDir, *manifest);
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

} // namespace kagami::cooker

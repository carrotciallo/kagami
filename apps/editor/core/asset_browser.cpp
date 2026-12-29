// SPDX-License-Identifier: Apache-2.0
#include "asset_browser.hpp"

#include "json_text.hpp"

#include <kagami/core/hash.hpp>
#include <kagami/core/json.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <set>
#include <span>
#include <system_error>
#include <utility>

namespace kagami::editor {
namespace {

constexpr std::string_view kMetaSuffix = ".meta.json";

[[nodiscard]] bool isHiddenDir(const std::filesystem::path& path) {
    const std::string name = path.filename().string();
    return !name.empty() && name.front() == '.';
}

[[nodiscard]] bool isReferenceTextFile(const std::filesystem::path& path) {
    const std::string name = path.filename().string();
    constexpr std::array<std::string_view, 11> kExts{
        ".scene.json",    ".material.json", ".sequence.json",  ".sound.json",
        ".music.json",    ".ui.json",       ".fontset.json",   ".prefab.json",
        ".procmesh.json", ".luau",          ".animgraph.json",
    };
    return std::ranges::any_of(kExts, [&](std::string_view ext) { return name.ends_with(ext); });
}

[[nodiscard]] bool isHexDigit(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

[[nodiscard]] bool isUuidBoundary(std::string_view text, std::size_t pos) noexcept {
    if (pos > 0 && isHexDigit(text[pos - 1])) {
        return false;
    }
    const std::size_t end = pos + 36;
    return end >= text.size() || !isHexDigit(text[end]);
}

[[nodiscard]] std::vector<std::filesystem::path> collectFiles(const std::filesystem::path& root,
                                                              const auto& predicate) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    auto it = std::filesystem::recursive_directory_iterator(root, ec);
    if (ec) {
        return out;
    }
    for (; it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        if (it->is_directory(ec) && !ec && isHiddenDir(it->path())) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec) && !ec && predicate(it->path())) {
            out.push_back(it->path());
        }
    }
    std::ranges::sort(out);
    return out;
}

struct GuidHit {
    Guid guid;
    std::size_t line = 1;
    std::size_t offset = 0;
};

[[nodiscard]] std::vector<GuidHit> extractGuids(std::string_view text) {
    std::vector<GuidHit> hits;
    std::size_t line = 1;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n') {
            ++line;
            continue;
        }
        if (i + 36 <= text.size() && text[i + 8] == '-' && text[i + 13] == '-' &&
            text[i + 18] == '-' && text[i + 23] == '-' && isUuidBoundary(text, i)) {
            if (const auto parsed = parseGuid(text.substr(i, 36)); parsed && !parsed->isNull()) {
                hits.push_back({.guid = *parsed, .line = line, .offset = i});
                i += 35;
            }
        }
    }
    return hits;
}

[[nodiscard]] std::vector<Guid> metaPreloadGuids(const std::filesystem::path& metaPath) {
    std::vector<Guid> out;
    const auto text = readText(metaPath);
    if (!text) {
        return out;
    }
    const auto doc = json::read(*text);
    if (!doc) {
        return out;
    }
    const yyjson_val* preload = yyjson_obj_get(yyjson_doc_get_root(doc->get()), "preload");
    if (!yyjson_is_arr(preload)) {
        return out;
    }
    for (std::size_t i = 0; i < yyjson_arr_size(preload); ++i) {
        const yyjson_val* item = yyjson_arr_get(preload, i);
        if (yyjson_is_str(item)) {
            if (const auto guid =
                    parseGuid(std::string_view(yyjson_get_str(item), yyjson_get_len(item)));
                guid && !guid->isNull()) {
                out.push_back(*guid);
            }
        }
    }
    return out;
}

struct Meta {
    Guid guid;
    std::string source; ///< Empty: the file beside it.
};

[[nodiscard]] Result<Meta> readMeta(const std::filesystem::path& path) {
    const auto text = readText(path);
    if (!text) {
        return std::unexpected(text.error());
    }
    const auto doc = json::read(*text);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const yyjson_val* root = yyjson_doc_get_root(doc->get());
    const auto member = [root](const char* key) {
        const yyjson_val* value = yyjson_obj_get(root, key);
        return yyjson_is_str(value) ? std::string_view(yyjson_get_str(value), yyjson_get_len(value))
                                    : std::string_view();
    };
    const auto guid = parseGuid(member("guid"));
    if (!guid || guid->isNull()) {
        return makeError(ErrorCode::InvalidArgument, "missing or invalid guid");
    }
    return Meta{.guid = *guid, .source = std::string(member("source"))};
}

} // namespace

std::string_view assetKindOf(const std::filesystem::path& path) {
    const std::string name = path.filename().string();
    if (name.ends_with(".glb") || name.ends_with(".vrm")) {
        return "model";
    }
    if (name.ends_with(".procmesh.json")) {
        return "procmesh";
    }
    if (name.ends_with(".material.json")) {
        return "material";
    }
    if (name.ends_with(".physmat.json")) {
        return "physics_material";
    }
    if (name.ends_with(".scene.json")) {
        return "scene";
    }
    if (name.ends_with(".prefab.json")) {
        return "prefab";
    }
    if (name.ends_with(".png") || name.ends_with(".jpg") || name.ends_with(".hdr")) {
        return "texture";
    }
    if (name.ends_with(".ies")) {
        return "light_profile";
    }
    if (name.ends_with(".wav")) {
        return "sound";
    }
    if (name.ends_with(".luau")) {
        return "script";
    }
    if (name.ends_with(".animgraph.json")) {
        return "animgraph";
    }
    if (name.ends_with(".sequence.json")) {
        return "sequence";
    }
    if (name.ends_with(".track.json")) {
        return "camera_track";
    }
    if (name.ends_with(".sound.json")) {
        return "sound_cue";
    }
    if (name.ends_with(".music.json")) {
        return "music";
    }
    if (name.ends_with(".ttf") || name.ends_with(".otf")) {
        return "font";
    }
    if (name.ends_with(".fontset.json")) {
        return "fontset";
    }
    if (name.ends_with(".ui.json")) {
        return "ui";
    }
    return "unknown";
}

std::vector<SourceAsset> scanSourceAssets(const std::filesystem::path& sourceRoot,
                                          std::span<const std::filesystem::path> searchPaths) {
    const auto metas = collectFiles(sourceRoot, [](const std::filesystem::path& p) {
        return p.filename().string().ends_with(kMetaSuffix);
    });
    std::vector<SourceAsset> assets;
    assets.reserve(metas.size());
    for (const std::filesystem::path& metaPath : metas) {
        std::string sourceName = metaPath.filename().string();
        sourceName.resize(sourceName.size() - kMetaSuffix.size());
        SourceAsset asset{.sourcePath = metaPath.parent_path() / sourceName, .metaPath = metaPath};
        asset.relativePath = asset.sourcePath.lexically_relative(sourceRoot).generic_string();
        const auto meta = readMeta(metaPath);
        if (!meta) {
            asset.error = meta.error().message;
        } else {
            asset.guid = meta->guid;
            if (!meta->source.empty()) {
                asset.sourcePath = metaPath.parent_path() / meta->source;
            }
            std::error_code ec;
            for (const std::filesystem::path& path : searchPaths) {
                if (std::filesystem::exists(asset.sourcePath, ec)) {
                    break;
                }
                asset.sourcePath = path / (meta->source.empty() ? sourceName : meta->source);
            }
            if (!std::filesystem::exists(asset.sourcePath, ec)) {
                asset.error = "source file not found";
            }
        }
        asset.kind = assetKindOf(asset.sourcePath);
        assets.push_back(std::move(asset));
    }
    std::ranges::sort(assets, {}, &SourceAsset::relativePath);
    return assets;
}

namespace {

[[nodiscard]] bool isContained(const std::filesystem::path& path) {
    return !path.is_absolute() && !path.has_root_name() && !std::ranges::contains(path, "..");
}

/// Writes a new file and its meta.
[[nodiscard]] Result<SourceAsset> addSource(const std::filesystem::path& sourceRoot,
                                            const std::filesystem::path& path,
                                            std::span<const std::byte> bytes) {
    const std::filesystem::path metaPath = path.string() + std::string(kMetaSuffix);
    std::error_code ec;
    if (std::filesystem::exists(path, ec) || std::filesystem::exists(metaPath, ec)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("asset already exists: {}", path.string()));
    }
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return makeError(ErrorCode::Io, std::format("cannot create {}: {}",
                                                    path.parent_path().string(), ec.message()));
    }
    const Guid guid = randomGuid();
    const std::string metaJson = std::format("{{\n  \"guid\": \"{}\"\n}}\n", toString(guid));
    return platform::writeFileAtomic(path, bytes, platform::Durability::Disk)
        .and_then([&] {
            return platform::writeFileAtomic(metaPath, std::as_bytes(std::span(metaJson)),
                                             platform::Durability::Disk);
        })
        .transform([&] {
            return SourceAsset{.sourcePath = path,
                               .metaPath = metaPath,
                               .relativePath = path.lexically_relative(sourceRoot).generic_string(),
                               .kind = std::string(assetKindOf(path)),
                               .guid = guid,
                               .error = {}};
        });
}

} // namespace

Result<SourceAsset> importFile(const std::filesystem::path& sourceRoot,
                               const std::filesystem::path& externalFile,
                               const std::filesystem::path& targetSubdir) {
    if (sourceRoot.empty() || externalFile.empty()) {
        return makeError(ErrorCode::InvalidArgument,
                         "sourceRoot and externalFile must not be empty");
    }
    if (!isContained(targetSubdir)) {
        return makeError(ErrorCode::InvalidArgument, "targetSubdir must be relative and contained");
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(externalFile, ec) || ec) {
        return makeError(ErrorCode::NotFound,
                         std::format("import source not found: {}", externalFile.string()));
    }
    return platform::readFile(externalFile).and_then([&](const std::vector<std::byte>& bytes) {
        return addSource(sourceRoot, sourceRoot / targetSubdir / externalFile.filename(), bytes);
    });
}

Result<SourceAsset> createSource(const std::filesystem::path& sourceRoot,
                                 const std::filesystem::path& name, std::string_view text) {
    if (name.empty() || !isContained(name)) {
        return makeError(ErrorCode::InvalidArgument, "the name must be a path in the project");
    }
    return addSource(sourceRoot, sourceRoot / name, std::as_bytes(std::span(text)));
}

std::vector<AssetUse> findUses(const std::filesystem::path& sourceRoot, const Guid& guid) {
    std::vector<AssetUse> uses;
    if (guid.isNull()) {
        return uses;
    }
    const auto textFiles = collectFiles(sourceRoot, isReferenceTextFile);
    for (const std::filesystem::path& file : textFiles) {
        const auto text = readText(file);
        if (!text) {
            continue;
        }
        for (const GuidHit& hit : extractGuids(*text)) {
            if (hit.guid == guid) {
                uses.push_back({.file = file, .context = std::format("line {}", hit.line)});
            }
        }
    }
    const auto metas = collectFiles(sourceRoot, [](const std::filesystem::path& p) {
        return p.filename().string().ends_with(kMetaSuffix);
    });
    for (const std::filesystem::path& meta : metas) {
        for (const Guid& preload : metaPreloadGuids(meta)) {
            if (preload == guid) {
                uses.push_back({.file = meta, .context = "preload"});
            }
        }
    }
    return uses;
}

std::vector<AssetUse> findMissingReferences(const std::filesystem::path& sourceRoot) {
    std::set<Guid> known;
    for (const SourceAsset& asset : scanSourceAssets(sourceRoot)) {
        if (!asset.guid.isNull()) {
            known.insert(asset.guid);
        }
    }
    std::vector<AssetUse> missing;
    const auto textFiles = collectFiles(sourceRoot, isReferenceTextFile);
    for (const std::filesystem::path& file : textFiles) {
        const auto text = readText(file);
        if (!text) {
            continue;
        }
        for (const GuidHit& hit : extractGuids(*text)) {
            if (!known.contains(hit.guid)) {
                missing.push_back(
                    {.file = file,
                     .context = std::format("line {}: {}", hit.line, toString(hit.guid))});
            }
        }
    }
    const auto metas = collectFiles(sourceRoot, [](const std::filesystem::path& p) {
        return p.filename().string().ends_with(kMetaSuffix);
    });
    for (const std::filesystem::path& meta : metas) {
        for (const Guid& preload : metaPreloadGuids(meta)) {
            if (!known.contains(preload)) {
                missing.push_back(
                    {.file = meta, .context = std::format("preload: {}", toString(preload))});
            }
        }
    }
    return missing;
}

Result<std::size_t> replaceGuidReferences(const std::filesystem::path& sourceRoot,
                                          const Guid& oldGuid, const Guid& newGuid) {
    if (oldGuid.isNull() || newGuid.isNull()) {
        return makeError(ErrorCode::InvalidArgument, "GUIDs for replacement must not be null");
    }
    if (oldGuid == newGuid) {
        return 0U;
    }
    const std::string replacement = toString(newGuid);
    std::size_t total = 0;
    const auto textFiles = collectFiles(sourceRoot, isReferenceTextFile);
    for (const std::filesystem::path& file : textFiles) {
        auto text = readText(file);
        if (!text) {
            return std::unexpected(text.error());
        }
        const std::vector<GuidHit> hits = extractGuids(*text);
        std::size_t replacedInFile = 0;
        for (const GuidHit& hit : hits) {
            if (hit.guid == oldGuid) {
                text->replace(hit.offset, 36, replacement);
                ++replacedInFile;
            }
        }
        if (replacedInFile > 0) {
            if (auto written = platform::writeFileAtomic(file, std::as_bytes(std::span(*text)),
                                                         platform::Durability::Disk);
                !written) {
                return std::unexpected(written.error());
            }
            total += replacedInFile;
        }
    }
    return total;
}

std::filesystem::path thumbnailCachePath(const std::filesystem::path& cacheDir, const Guid& guid,
                                         Hash128 content) {
    return cacheDir / "thumbnails" /
           std::format("{}_{:016x}{:016x}.png", toString(guid), content.high, content.low);
}

} // namespace kagami::editor

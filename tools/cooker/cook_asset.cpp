// SPDX-License-Identifier: Apache-2.0
// Per-source cooking: meta sidecars and what every kind of source becomes.

#include "cook_audio.hpp"
#include "cook_collision.hpp"
#include "cook_environment.hpp"
#include "cook_font_set.hpp"
#include "cook_ies.hpp"
#include "cook_material.hpp"
#include "cook_model.hpp"
#include "cook_motion_graph.hpp"
#include "cook_scene.hpp"
#include "cook_sound_assets.hpp"
#include "cook_timeline.hpp"
#include "json_members.hpp"
#include "output.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/core/log.hpp>
#include <kagami/physics/collider.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/render_2d/text.hpp>
#include <kagami/runtime/camera_track.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/ktx2.hpp>
#include <kagami/runtime/motion_graph.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/tsnc.hpp>
#include <kagami/runtime/ui_document.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace kagami::cooker {
namespace {

using runtime::cooked::AssetType;

enum class SourceKind : std::uint8_t {
    Gltf,
    ProcMesh,
    Texture,
    Scene,
    LightProfile,
    PhysicsMaterial,
    Sound,
    Script,
    MotionGraph,
    Sequence,
    CameraTrack,
    SoundCue,
    Music,
    Font,
    FontSet,
    UiDocument,
    Material,
    NeuralTextureSet
};

[[nodiscard]] Result<SourceKind> kindOf(const std::filesystem::path& path) {
    const std::string name = path.filename().string();
    if (name.ends_with(".glb") || name.ends_with(".vrm")) { // VRM 1.0 files are GLB.
        return SourceKind::Gltf;
    }
    if (name.ends_with(".procmesh.json")) {
        return SourceKind::ProcMesh;
    }
    if (name.ends_with(".physmat.json")) {
        return SourceKind::PhysicsMaterial;
    }
    if (name.ends_with(".scene.json")) {
        return SourceKind::Scene;
    }
    if (name.ends_with(".png") || name.ends_with(".jpg") || name.ends_with(".hdr")) {
        return SourceKind::Texture;
    }
    if (name.ends_with(".ies")) {
        return SourceKind::LightProfile;
    }
    if (name.ends_with(".wav")) {
        return SourceKind::Sound;
    }
    if (name.ends_with(".luau")) {
        return SourceKind::Script;
    }
    if (name.ends_with(".animgraph.json")) {
        return SourceKind::MotionGraph;
    }
    if (name.ends_with(".sequence.json")) {
        return SourceKind::Sequence;
    }
    if (name.ends_with(".track.json")) {
        return SourceKind::CameraTrack;
    }
    if (name.ends_with(".sound.json")) {
        return SourceKind::SoundCue;
    }
    if (name.ends_with(".music.json")) {
        return SourceKind::Music;
    }
    if (name.ends_with(".ttf") || name.ends_with(".otf")) {
        return SourceKind::Font;
    }
    if (name.ends_with(".fontset.json")) {
        return SourceKind::FontSet;
    }
    if (name.ends_with(".ui.json")) {
        return SourceKind::UiDocument;
    }
    if (name.ends_with(".material.json")) {
        return SourceKind::Material;
    }
    if (name.ends_with(".ktsnc")) {
        return SourceKind::NeuralTextureSet;
    }
    return makeError(ErrorCode::Unsupported, std::format("{}: unknown source type", name));
}

[[nodiscard]] Result<std::filesystem::path>
resolve(const CookOptions& options, const std::filesystem::path& metaDir, std::string_view name) {
    const std::filesystem::path relative(name);
    if (name.empty() || name.contains('\0') || relative.is_absolute() || relative.has_root_name() ||
        name.contains(':') || name.contains('\\') ||
        std::ranges::any_of(relative, [](const auto& part) { return part == ".."; })) {
        return makeError(ErrorCode::InvalidArgument, "source path must be relative and contained");
    }
    std::error_code error;
    std::filesystem::path local = metaDir / relative;
    if (std::filesystem::exists(local, error) && !error) {
        return local;
    }
    error.clear();
    for (const std::filesystem::path& dir : options.searchPaths) {
        if (std::filesystem::exists(dir / relative, error) && !error) {
            return dir / relative;
        }
        error.clear();
    }
    return makeError(
        ErrorCode::NotFound,
        std::format("source '{}' not found beside its meta or on the search path", name));
}

[[nodiscard]] Result<TextureRole> roleOf(std::string_view role) {
    if (role.empty() || role == "color") {
        return TextureRole::Color;
    }
    if (role == "data") {
        return TextureRole::Data;
    }
    if (role == "hdr" || role == "environment") {
        return TextureRole::Hdr;
    }
    return makeError(ErrorCode::InvalidArgument, std::format("unknown texture role '{}'", role));
}

/// The table that light sampling reads, and the image as its sub-asset.
[[nodiscard]] Result<void> cookEnvironmentMap(Output& out, const Source& source, JobSystem* jobs) {
    auto map = cookEnvironment(source.bytes, jobs);
    if (!map) {
        return std::unexpected(map.error());
    }
    map->environment.image = deriveGuid(source.guid, "image");
    return out
        .add(map->environment.image, "image", AssetType::Texture, runtime::writeKtx2(map->image))
        .and_then([&] {
            return out.add(source.guid, {}, AssetType::Environment,
                           runtime::writeCookedEnvironment(map->environment),
                           {map->environment.image});
        });
}

/// Collects all prefab GUIDs transitively referenced by `sceneJson` (cycle-safe, depth-bounded).
[[nodiscard]] std::vector<Guid> collectReferencedPrefabs(std::string_view sceneJson,
                                                         const runtime::PrefabResolver& resolver) {
    std::vector<Guid> out;
    std::set<Guid> seen;
    struct Frame {
        std::string text;
        std::size_t depth = 0;
    };
    std::vector<Frame> queue;
    queue.push_back({.text = std::string(sceneJson), .depth = 0});
    while (!queue.empty()) {
        const Frame current = std::move(queue.back());
        queue.pop_back();
        const auto metadata = runtime::parseSceneMetadata(current.text);
        if (!metadata) {
            continue;
        }
        for (const runtime::PrefabInstance& inst : metadata->prefabs) {
            if (!seen.insert(inst.prefab).second) {
                continue;
            }
            out.push_back(inst.prefab);
            if (resolver && current.depth + 1 < 8) {
                if (auto text = resolver(inst.prefab); text) {
                    queue.push_back({.text = std::move(*text), .depth = current.depth + 1});
                }
            }
        }
    }
    return out;
}

[[nodiscard]] Result<void> cookScene(Output& out, const Source& source,
                                     const runtime::PrefabResolver& prefabs) {
    const std::string_view text = asText(source.bytes);
    auto registry = runtime::parseSceneJson(text, prefabs);
    if (!registry) {
        return std::unexpected(registry.error());
    }
    registry->resource<runtime::Level>() = {}; // Set by whoever loads the scene.
    const auto meta = parseJson(source.meta, source.path.string());
    if (!meta) {
        return std::unexpected(meta.error());
    }
    const std::vector<Guid> referencedPrefabs = collectReferencedPrefabs(text, prefabs);
    auto dependencies = sceneDependencies(*registry, yyjson_doc_get_root(meta->get()),
                                          source.path.string(), referencedPrefabs);
    if (!dependencies) {
        return std::unexpected(dependencies.error());
    }
    return out.add(source.guid, {}, AssetType::Scene, runtime::writeCookedScene(*registry),
                   std::move(*dependencies));
}

/// Cooks a JSON source into one artifact.
[[nodiscard]] Result<void> cookJson(Output& out, const Source& source, AssetType type,
                                    const auto& parse, const auto& write,
                                    const auto& dependencies) {
    const auto doc = parseJson(source.bytes, source.path.string());
    if (!doc) {
        return std::unexpected(doc.error());
    }
    return parse(yyjson_doc_get_root(doc->get())).and_then([&](const auto& asset) {
        return out.add(source.guid, {}, type, write(asset), dependencies(asset));
    });
}

// NOLINTNEXTLINE(misc-no-recursion): the depth of the document, which its reader limits
void collectImages(const runtime::UiDocumentNode& node, std::set<std::string>& names) {
    if (!node.desc.image.empty()) {
        names.insert(node.desc.image);
    }
    for (const runtime::UiDocumentNode& child : node.children) {
        collectImages(child, names);
    }
}

/// The textures that the nodes of a UI show, each once.
[[nodiscard]] Result<std::vector<Guid>> imagesOf(const runtime::UiDocumentNode& root) {
    std::set<std::string> names;
    collectImages(root, names);
    std::vector<Guid> images;
    for (const std::string& name : names) {
        const std::optional<Guid> guid = parseGuid(name);
        if (!guid) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("image: expected a GUID, not '{}'", name));
        }
        images.push_back(*guid);
    }
    return images;
}

/// A WAV file; the "sound" object of its meta may choose the "format" (docs/audio.md §6).
[[nodiscard]] Result<void> cookSound(Output& out, const Source& source) {
    const auto doc = parseJson(source.meta, source.path.string());
    if (!doc) {
        return std::unexpected(doc.error());
    }
    Members m(yyjson_obj_get(yyjson_doc_get_root(doc->get()), "sound"), "sound", {"format"});
    const std::string_view name = m.text("format");
    if (auto valid = m.result(); !valid) {
        return valid;
    }
    auto format = SoundFormat::Auto;
    if (name == "pcm") {
        format = SoundFormat::Pcm;
    } else if (name == "opus") {
        format = SoundFormat::Opus;
    } else if (!name.empty()) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format(R"(sound.format '{}': "pcm" or "opus")", name));
    }
    return cookAudio(source.bytes, format).and_then([&](const audio::Sound& sound) {
        return out.add(source.guid, {}, AssetType::Sound, audio::writeSound(sound));
    });
}

} // namespace

Result<Source> loadSource(const CookOptions& options, const std::filesystem::path& metaPath) {
    auto meta = platform::readFile(metaPath);
    if (!meta) {
        return std::unexpected(meta.error());
    }
    auto doc = parseJson(*meta, metaPath.string());
    if (!doc) {
        return std::unexpected(doc.error());
    }
    Members m(yyjson_doc_get_root(doc->get()), metaPath.string(),
              {"guid", "role", "source", "toon", "subsurface", "collision", "animation", "head",
               "sound", "acoustic", "preload", "clips", "ik"});
    const std::optional<Guid> guid = parseGuid(m.text("guid"));
    const std::string_view roleName = m.text("role");
    const std::string_view named = m.text("source");
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    if (!guid || guid->isNull()) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format(R"({}: missing or invalid "guid" (for example "{}"))",
                                     metaPath.string(), toString(randomGuid())));
    }
    auto role = roleOf(roleName);
    if (!role) {
        return std::unexpected(role.error());
    }
    // `<name>.meta.json` describes `<name>` unless it names a `source` on the search path.
    std::string name = metaPath.filename().string();
    name.resize(name.size() - std::string_view(".meta.json").size());
    if (!named.empty()) {
        name = named;
    }
    auto path = resolve(options, metaPath.parent_path(), name);
    if (!path) {
        return std::unexpected(path.error());
    }
    for (const char* key : {"toon", "subsurface", "animation", "head", "acoustic", "clips", "ik"}) {
        if (yyjson_obj_get(yyjson_doc_get_root(doc->get()), key) != nullptr &&
            kindOf(*path).value_or(SourceKind::Texture) != SourceKind::Gltf) {
            return makeError(
                ErrorCode::InvalidArgument,
                std::format(R"({}: "{}" applies to glTF models only)", metaPath.string(), key));
        }
    }
    const bool collides = yyjson_obj_get(yyjson_doc_get_root(doc->get()), "collision") != nullptr;
    const SourceKind kind = kindOf(*path).value_or(SourceKind::Texture);
    if (collides && kind != SourceKind::Gltf && kind != SourceKind::ProcMesh) {
        return makeError(
            ErrorCode::InvalidArgument,
            std::format(R"({}: "collision" applies to glTF models and procmeshes only)",
                        metaPath.string()));
    }
    if (yyjson_obj_get(yyjson_doc_get_root(doc->get()), "sound") != nullptr &&
        kind != SourceKind::Sound) {
        return makeError(
            ErrorCode::InvalidArgument,
            std::format(R"({}: "sound" applies to WAV files only)", metaPath.string()));
    }
    if (yyjson_obj_get(yyjson_doc_get_root(doc->get()), "preload") != nullptr &&
        kind != SourceKind::Scene) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format(R"({}: "preload" applies to scenes only)", metaPath.string()));
    }
    auto bytes = platform::readFile(*path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    BinaryWriter keyed;
    keyed.u32(kCookerVersion);
    keyed.u32(runtime::cooked::kSchemaVersion);
    keyed.u32(runtime::kSchemaVersion);
    if (collides) {
        keyed.u32(physics::colliderFormat());
    }
    keyed.u64(meta->size());
    const auto sourceSize = static_cast<std::uint64_t>(bytes->size());
    const std::array parts{keyed.view(), std::span<const std::byte>(*meta),
                           std::as_bytes(std::span(&sourceSize, 1)),
                           std::span<const std::byte>(*bytes)};
    const auto key = hash128(parts);
    std::string stem = metaPath.filename().string();
    stem.resize(std::min(stem.find('.'), stem.size()));
    return Source{.guid = *guid,
                  .name = std::move(stem),
                  .path = std::move(*path),
                  .role = *role,
                  .environment = roleName == "environment",
                  .bytes = std::move(*bytes),
                  .meta = std::move(*meta),
                  .key = key};
}

Result<CookRecord> cookSource(const CookOptions& options, const Source& source, CookStats& stats,
                              const runtime::PrefabResolver& prefabs) {
    auto kind = kindOf(source.path);
    if (!kind) {
        return std::unexpected(kind.error());
    }
    Output out{
        .options = &options, .stats = &stats, .record = {.key = source.key}, .name = source.name};
    Result<void> cooked;
    switch (*kind) {
    case SourceKind::Gltf:
        cooked = cookGltf(out, source);
        break;
    case SourceKind::ProcMesh:
        cooked = cookProcMesh(out, source);
        break;
    case SourceKind::Scene:
        cooked = cookScene(out, source, prefabs);
        break;
    case SourceKind::Texture: {
        if (source.environment) {
            cooked = cookEnvironmentMap(out, source, options.jobs);
            break;
        }
        auto texture = cookTexture(source.bytes, source.role, options.jobs);
        cooked = texture
                     ? out.add(source.guid, {}, AssetType::Texture, runtime::writeKtx2(*texture))
                     : std::unexpected(texture.error());
        break;
    }
    case SourceKind::PhysicsMaterial: {
        const auto doc = parseJson(source.bytes, source.path.string());
        if (!doc) {
            return std::unexpected(doc.error());
        }
        const auto material = parsePhysicsMaterial(yyjson_doc_get_root(doc->get()));
        cooked = material ? out.add(source.guid, {}, AssetType::PhysicsMaterial,
                                    runtime::writeCookedPhysicsMaterial(*material))
                          : std::unexpected(material.error());
        break;
    }
    case SourceKind::LightProfile: {
        auto profile = cookIes(source.bytes);
        cooked = profile ? out.add(source.guid, {}, AssetType::LightProfile,
                                   runtime::writeCookedLightProfile(*profile))
                         : std::unexpected(profile.error());
        break;
    }
    case SourceKind::Sound:
        cooked = cookSound(out, source);
        break;
    case SourceKind::Script:
        cooked = runtime::checkScript(asText(source.bytes)).and_then([&] {
            return out.add(source.guid, {}, AssetType::Script, source.bytes);
        });
        break;
    case SourceKind::MotionGraph:
        cooked = cookJson(out, source, AssetType::MotionGraph, parseMotionGraph,
                          runtime::writeMotionGraph,
                          [](const runtime::MotionGraph&) { return std::vector<Guid>{}; });
        break;
    case SourceKind::Sequence:
        cooked = cookJson(out, source, AssetType::Sequence, parseTimeline, runtime::writeTimeline,
                          timelineDependencies);
        break;
    case SourceKind::CameraTrack:
        cooked = runtime::parseCameraTrack(asText(source.bytes))
                     .and_then([&](const runtime::CameraTrack& track) {
                         return out.add(source.guid, {}, AssetType::CameraTrack,
                                        runtime::writeCameraTrack(track));
                     });
        break;
    case SourceKind::SoundCue:
        cooked = cookJson(out, source, AssetType::SoundCue, parseCue, runtime::writeCue,
                          [](const runtime::SoundCue& cue) { return dependenciesOf(cue); });
        break;
    case SourceKind::Music:
        cooked = cookJson(out, source, AssetType::Music, parseMusicPiece, runtime::writeMusicPiece,
                          [](const runtime::MusicPiece& piece) { return dependenciesOf(piece); });
        break;
    case SourceKind::Font: // Only a file that the UI can load.
        cooked = render_2d::FontLibrary().addFont(source.bytes).and_then([&](render_2d::FontId) {
            return out.add(source.guid, {}, AssetType::Font, source.bytes);
        });
        break;
    case SourceKind::FontSet:
        cooked = cookJson(out, source, AssetType::FontSet, parseFontSet, runtime::writeFontSet,
                          [](const runtime::FontSet& set) { return dependenciesOf(set); });
        break;
    case SourceKind::UiDocument: // Only one that the UI can load.
        cooked = runtime::parseUiDocument(asText(source.bytes))
                     .and_then([](const runtime::UiDocument& document) {
                         return imagesOf(document.root);
                     })
                     .and_then([&](std::vector<Guid> images) {
                         return out.add(source.guid, {}, AssetType::UiDocument, source.bytes,
                                        std::move(images));
                     });
        break;
    case SourceKind::Material:
        cooked = cookMaterial(out, source);
        break;
    case SourceKind::NeuralTextureSet:
        cooked = runtime::readTsnc(source.bytes)
                     .and_then([](const runtime::TsncTextureSet& set) -> Result<void> {
                         if (set.maps.empty()) {
                             return makeError(
                                 ErrorCode::InvalidArgument,
                                 "cooked .ktsnc must include a v2 map table (at least 1 map)");
                         }
                         return {};
                     })
                     .and_then([&] {
                         return out.add(source.guid, {}, AssetType::NeuralTextureSet, source.bytes);
                     });
        break;
    }
    if (!cooked) {
        return std::unexpected(
            Error{.code = cooked.error().code,
                  .message = std::format("{}: {}", source.path.string(), cooked.error().message)});
    }
    return std::move(out.record);
}

} // namespace kagami::cooker

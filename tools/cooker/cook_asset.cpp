// SPDX-License-Identifier: Apache-2.0
// Per-source cooking: meta sidecars, glTF models, procedural meshes, textures and scenes.

#include "cook_acoustic.hpp"
#include "cook_audio.hpp"
#include "cook_collision.hpp"
#include "cook_ies.hpp"
#include "cook_mesh.hpp"
#include "cook_motion_graph.hpp"
#include "cook_procmesh.hpp"
#include "cook_scene.hpp"
#include "cook_sound_assets.hpp"
#include "cook_timeline.hpp"
#include "cook_toon.hpp"
#include "cooker.hpp"
#include "ingest_gltf.hpp"
#include "json_members.hpp"

#include <kagami/animation/animation_set.hpp>
#include <kagami/core/binary_io.hpp>
#include <kagami/core/json.hpp>
#include <kagami/core/log.hpp>
#include <kagami/physics/collider.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/ktx2.hpp>
#include <kagami/runtime/motion_graph.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace kagami::cooker {
namespace {

using runtime::cooked::AssetType;

[[nodiscard]] std::string_view asText(std::span<const std::byte> bytes) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): UTF-8 bytes viewed as chars.
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

[[nodiscard]] Result<json::Doc> parseJson(std::span<const std::byte> bytes,
                                          const std::string& what) {
    auto doc = json::read(asText(bytes));
    if (!doc) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: {}", what, doc.error().message));
    }
    return doc;
}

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
    SoundCue,
    Music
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
    if (name.ends_with(".sound.json")) {
        return SourceKind::SoundCue;
    }
    if (name.ends_with(".music.json")) {
        return SourceKind::Music;
    }
    return makeError(ErrorCode::Unsupported, std::format("{}: unknown source type", name));
}

[[nodiscard]] const char* extensionOf(AssetType type) {
    switch (type) {
    case AssetType::Mesh:
        return "kmesh";
    case AssetType::Texture:
        return "ktx2";
    case AssetType::Model:
        return "kmodel";
    case AssetType::Scene:
        return "kscene";
    case AssetType::LightProfile:
        return "kies";
    case AssetType::Collider:
        return "kcol";
    case AssetType::PhysicsMaterial:
        return "kphysmat";
    case AssetType::Animation:
        return "kanim";
    case AssetType::Sound:
        return "kaudio";
    case AssetType::Script:
        return "luau";
    case AssetType::MotionGraph:
        return "kgraph";
    case AssetType::Sequence:
        return "kseq";
    case AssetType::SoundCue:
        return "kcue";
    case AssetType::Music:
        return "kmusic";
    }
    return "bin";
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
    if (role == "hdr") {
        return TextureRole::Hdr;
    }
    return makeError(ErrorCode::InvalidArgument, std::format("unknown texture role '{}'", role));
}

/// Collects the artifacts of one source.
struct Output {
    const CookOptions* options = nullptr;
    CookStats* stats = nullptr;
    CookRecord record;

    std::string_view name; ///< Of the source; sub-assets append "/<sub-path>".

    /// Stores `bytes` as `<out>/data/<hash>.<ext>` unless that file exists and records it.
    [[nodiscard]] Result<void> add(const Guid& guid, std::string_view subPath, AssetType type,
                                   std::span<const std::byte> bytes,
                                   std::vector<Guid> dependencies = {}) {
        const Hash128 hash = hash128(bytes);
        const std::string path = std::format("data/{}.{}", toHex(hash), extensionOf(type));
        runtime::cooked::ManifestEntry entry{
            .guid = guid, .type = type, .contentHash = {hash.high, hash.low}, .size = bytes.size()};
        std::ranges::copy(path, entry.path.begin());
        // Longer names are cut to fit; they serve humans and lookups by short stems.
        const std::string fullName =
            subPath.empty() ? std::string(name) : std::format("{}/{}", name, subPath);
        std::ranges::copy(std::string_view(fullName).substr(0, entry.name.size() - 1),
                          entry.name.begin());
        // Content-addressed: an existing file is reused only when it holds these bytes, so a
        // recook repairs a damaged artifact.
        const std::filesystem::path file = options->outDir / path;
        std::error_code error;
        const bool present = std::filesystem::exists(file, error);
        if (error) {
            return makeError(ErrorCode::Io,
                             std::format("cannot inspect {}: {}", file.string(), error.message()));
        }
        bool reusable = false;
        if (present) {
            const auto existing = platform::readFile(file);
            reusable = existing && std::ranges::equal(*existing, bytes);
        }
        if (!reusable) {
            if (auto written = platform::writeFileAtomic(file, bytes); !written) {
                return std::unexpected(written.error());
            }
            ++stats->written;
        }
        record.entries.push_back(entry);
        record.dependencies.push_back(std::move(dependencies));
        return {};
    }
};

/// Applies a model meta's "subsurface" object (glTF material name -> {"meanFreePath": [r, g, b]}
/// in meters, linear Rec.709 order) to `materials` (docs/rendering.md §14). Without
/// "meanFreePath" it is the material's KHR_materials_volume attenuationDistance * attenuationColor.
[[nodiscard]] Result<void> applySubsurface(const yyjson_val* overrides,
                                           std::span<const std::string> names,
                                           std::vector<runtime::cooked::Material>& materials) {
    if (overrides == nullptr) {
        return {};
    }
    if (!yyjson_is_obj(overrides)) {
        return makeError(ErrorCode::InvalidArgument, "subsurface: expected an object");
    }
    yyjson_obj_iter iter = yyjson_obj_iter_with(overrides);
    while (yyjson_val* key = yyjson_obj_iter_next(&iter)) {
        const std::string name(yyjson_get_str(key), yyjson_get_len(key));
        const std::string path = std::format("subsurface.{}", name);
        const auto matches = std::ranges::count(names, name);
        if (name.empty() || matches != 1) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}: {} model materials have this name (need one)", path,
                                         name.empty() ? 0 : matches));
        }
        runtime::cooked::Material& material =
            materials.at(static_cast<std::size_t>(std::ranges::find(names, name) - names.begin()));
        const Vec3 volume = material.attenuationColor * material.attenuationDistance;
        Members m(yyjson_obj_iter_get_val(key), path, {"meanFreePath"});
        const Vec3 radius = m.vec3("meanFreePath", volume);
        if (auto valid = m.result(); !valid) {
            return valid;
        }
        const std::array components{radius.x, radius.y, radius.z};
        // NaN fails the comparison too.
        if (!std::ranges::all_of(components, [](float r) { return r >= 0.0F && r < 1e3F; }) ||
            std::ranges::all_of(components, [](float r) { return r == 0.0F; })) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}: the mean free path must be finite, non-negative and "
                                         "nonzero (give meanFreePath or a KHR_materials_volume "
                                         "attenuationDistance)",
                                         path));
        }
        material.subsurfaceRadius = radius;
    }
    return {};
}

void grow(runtime::CookedModel& model, const Vec3& low, const Vec3& high) {
    model.boundsMin = {std::min(model.boundsMin.x, low.x), std::min(model.boundsMin.y, low.y),
                       std::min(model.boundsMin.z, low.z)};
    model.boundsMax = {std::max(model.boundsMax.x, high.x), std::max(model.boundsMax.y, high.y),
                       std::max(model.boundsMax.z, high.z)};
}

/// `p` moved by the palette of its skin.
[[nodiscard]] Vec3 posed(const gpu::Float3& p, const gpu::SkinInfluence& influence,
                         std::span<const gpu::Float3x4> palette) {
    Vec3 out{};
    for (std::uint32_t k = 0; k < 4; ++k) {
        const auto half = [k](const gpu::UInt2& pair) {
            return ((k < 2 ? pair.x : pair.y) >> (16 * (k % 2))) & 0xffffU;
        };
        const auto& rows = palette[half(influence.joints)].rows;
        const auto along = [&p](const gpu::Float4& row) {
            return (row.x * p.x) + (row.y * p.y) + (row.z * p.z) + row.w;
        };
        out = out + (Vec3{along(rows[0]), along(rows[1]), along(rows[2])} *
                     (static_cast<float>(half(influence.weights)) / 65535.0F));
    }
    return out;
}

/// Adds the bounds of a cooked mesh; `palette` holds the skin of a skinned one at rest.
void growByMesh(runtime::CookedModel& model, const runtime::CookedMesh& mesh,
                std::span<const gpu::Float3x4> palette) {
    if (mesh.influences.empty()) {
        grow(model, mesh.boundsMin, mesh.boundsMax);
        return;
    }
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
        const Vec3 p = posed(mesh.vertices[i].position, mesh.influences[i], palette);
        grow(model, p, p);
    }
}

/// Stores the .kanim of a model and returns the palette of every skin at rest.
[[nodiscard]] Result<std::vector<std::vector<gpu::Float3x4>>>
addAnimation(Output& out, const Guid& guid, const animation::AnimationSource& source) {
    const std::vector<std::byte> bytes = animation::writeAnimationSet(source);
    const auto set = animation::AnimationSet::load(bytes);
    if (!set) {
        return std::unexpected(set.error());
    }
    animation::Pose rest;
    set->rest(rest);
    std::vector<std::vector<gpu::Float3x4>> palettes;
    for (const animation::Skin& skin : set->skins()) {
        const auto index = static_cast<std::uint32_t>(palettes.size());
        set->skinMatrices(index, rest, palettes.emplace_back(skin.joints.size()));
    }
    if (auto added = out.add(guid, "animation", AssetType::Animation, bytes); !added) {
        return std::unexpected(added.error());
    }
    return palettes;
}

/// Adds the textures of every slot to `dependencies`.
void addTextureDependencies(const runtime::CookedModel& model, std::vector<Guid>& dependencies) {
    // Every texture slot: an embedded image's GUID depends on its model, index and role, not on
    // its bytes, so only the dependency hash notices an edit. Update with cooked::Material.
    static_assert(sizeof(runtime::cooked::Material) == 448);
    for (const runtime::cooked::Material& material : model.materials) {
        for (const Guid& texture :
             {material.baseColor, material.normal, material.metalRough, material.emissiveTexture,
              material.transmissionTexture, material.thicknessTexture, material.clearcoatTexture,
              material.clearcoatRoughnessTexture, material.clearcoatNormalTexture,
              material.sheenColorTexture, material.sheenRoughnessTexture,
              material.anisotropyTexture, material.iridescenceTexture,
              material.iridescenceThicknessTexture, material.diffuseTransmissionTexture,
              material.diffuseTransmissionColorTexture}) {
            if (!texture.isNull() && !std::ranges::contains(dependencies, texture)) {
                dependencies.push_back(texture);
            }
        }
    }
    static_assert(sizeof(runtime::cooked::ToonMaterial) == 256);
    for (const runtime::cooked::ToonMaterial& t : model.toon) {
        for (const Guid& texture :
             {t.shadeMultiplyTexture, t.shadingShiftTexture, t.rimMultiplyTexture,
              t.shadowMaskTexture, t.faceTexture, t.highlightShiftTexture}) {
            if (!texture.isNull() && !std::ranges::contains(dependencies, texture)) {
                dependencies.push_back(texture);
            }
        }
    }
}

[[nodiscard]] Result<void>
cookModel(Output& out, const Guid& guid, std::vector<runtime::cooked::Material> materials,
          std::vector<IngestedPart> parts, std::vector<runtime::cooked::ToonMaterial> toon,
          const animation::AnimationSource& animation, std::uint32_t headSkin) {
    constexpr float kInf = std::numeric_limits<float>::infinity();
    runtime::CookedModel model{.boundsMin = Vec3{kInf, kInf, kInf},
                               .boundsMax = Vec3{-kInf, -kInf, -kInf},
                               .materials = std::move(materials),
                               .parts = {},
                               .toon = std::move(toon),
                               .animation = {},
                               .headSkin = headSkin};
    std::vector<Guid> dependencies;
    std::vector<std::vector<gpu::Float3x4>> restPalettes;
    if (!animation.skeleton.empty()) {
        model.animation = deriveGuid(guid, "animation");
        dependencies.push_back(model.animation);
        auto palettes = addAnimation(out, model.animation, animation);
        if (!palettes) {
            return std::unexpected(palettes.error());
        }
        restPalettes = std::move(*palettes);
    }
    for (IngestedPart& part : parts) {
        const runtime::cooked::Material& material = model.materials[part.material];
        const bool emits = !material.emissiveTexture.isNull() || material.emissive.x > 0.0F ||
                           material.emissive.y > 0.0F || material.emissive.z > 0.0F;
        const bool skinned = part.skin != runtime::cooked::kNoSkin;
        auto cooked = skinned ? cookSkinnedMesh(std::move(part.vertices),
                                                std::move(part.influences), std::move(part.indices))
                              : cookMesh(std::move(part.vertices), std::move(part.indices),
                                         emits ? MeshPages::Single : MeshPages::Split);
        if (!cooked) {
            return std::unexpected(Error{cooked.error().code,
                                         std::format("{}: {}", part.name, cooked.error().message)});
        }
        const runtime::CookedMesh& mesh = *cooked;
        growByMesh(model, mesh,
                   skinned ? std::span<const gpu::Float3x4>(restPalettes[part.skin])
                           : std::span<const gpu::Float3x4>());
        if (auto added =
                out.add(part.guid, part.name, AssetType::Mesh, runtime::writeCookedMesh(mesh));
            !added) {
            return added;
        }
        model.parts.push_back({.mesh = part.guid, .material = part.material, .skin = part.skin});
        dependencies.push_back(part.guid);
    }
    addTextureDependencies(model, dependencies);
    return out.add(guid, {}, AssetType::Model, runtime::writeCookedModel(model),
                   std::move(dependencies));
}

/// The "collision" object of the parsed `meta`, or none.
[[nodiscard]] Result<std::optional<CollisionRecipe>> collisionOf(const json::Doc& meta) {
    const yyjson_val* json = yyjson_obj_get(yyjson_doc_get_root(meta.get()), "collision");
    if (json == nullptr) {
        return std::optional<CollisionRecipe>{};
    }
    return parseCollision(json).transform(
        [](CollisionRecipe&& recipe) { return std::optional(std::move(recipe)); });
}

/// Adds the collider sub-asset of a model.
[[nodiscard]] Result<void> addCollider(Output& out, const Guid& model, ColliderMode mode,
                                       std::span<const CollisionPart> parts) {
    const auto collider = cookCollision(mode, parts, out.name);
    if (!collider) {
        return std::unexpected(collider.error());
    }
    std::vector<Guid> dependencies;
    std::ranges::copy_if(collider->materials, std::back_inserter(dependencies),
                         [](const Guid& guid) { return !guid.isNull(); });
    const Guid guid = deriveGuid(model, "collision");
    logInfo("{}: collider {}", out.name, toString(guid)); // For RigidBody::collider.
    return out.add(guid, "collision", AssetType::Collider, runtime::writeCookedCollider(*collider),
                   std::move(dependencies));
}

/// What `meta` says about reading a model; the result refers to its strings.
[[nodiscard]] Result<IngestOptions> ingestOptions(yyjson_val const* meta,
                                                  std::string_view skipNodes) {
    const yyjson_val* animation = yyjson_obj_get(meta, "animation");
    if (animation != nullptr && !yyjson_is_bool(animation)) {
        return makeError(ErrorCode::InvalidArgument, "animation: expected true or false");
    }
    const yyjson_val* head = yyjson_obj_get(meta, "head");
    if (head != nullptr && (!yyjson_is_str(head) || yyjson_get_len(head) == 0)) {
        return makeError(ErrorCode::InvalidArgument, "head: expected the name of a joint");
    }
    auto clips = parseClipOptions(yyjson_obj_get(meta, "clips"));
    if (!clips) {
        return std::unexpected(clips.error());
    }
    auto ik = parseIkOptions(yyjson_obj_get(meta, "ik"));
    if (!ik) {
        return std::unexpected(ik.error());
    }
    return IngestOptions{.skipNodes = skipNodes,
                         .animation = animation == nullptr || yyjson_get_bool(animation),
                         .head = head != nullptr ? yyjson_get_str(head) : "",
                         .clips = std::move(*clips),
                         .ik = std::move(*ik)};
}

[[nodiscard]] Result<void> cookGltf(Output& out, const Source& source) {
    const auto meta = parseJson(source.meta, "meta");
    if (!meta) {
        return std::unexpected(meta.error());
    }
    const auto collision = collisionOf(*meta);
    if (!collision) {
        return std::unexpected(collision.error());
    }
    const auto options =
        ingestOptions(yyjson_doc_get_root(meta->get()),
                      *collision ? std::string_view((*collision)->nodes) : std::string_view{});
    if (!options) {
        return std::unexpected(options.error());
    }
    auto ingested = ingestGltf(source.bytes, source.guid, *options);
    if (!ingested) {
        return std::unexpected(ingested.error());
    }
    for (const IngestedImage& image : ingested->images) {
        auto texture = cookTexture(image.encoded, image.role, out.options->jobs);
        if (!texture) {
            return std::unexpected(texture.error());
        }
        if (auto added =
                out.add(image.guid, image.name, AssetType::Texture, runtime::writeKtx2(*texture));
            !added) {
            return added;
        }
    }
    if (*collision) {
        const auto parts = collisionParts(*ingested->data, **collision);
        if (!parts) {
            return std::unexpected(parts.error());
        }
        if (auto added = addCollider(out, source.guid, (*collision)->mode, *parts); !added) {
            return added;
        }
    }
    if (auto applied = applyToonOverrides(yyjson_obj_get(yyjson_doc_get_root(meta->get()), "toon"),
                                          ingested->materialNames, ingested->toon);
        !applied) {
        return applied;
    }
    if (auto applied =
            applySubsurface(yyjson_obj_get(yyjson_doc_get_root(meta->get()), "subsurface"),
                            ingested->materialNames, ingested->materials);
        !applied) {
        return applied;
    }
    if (auto applied = applyAcoustic(yyjson_obj_get(yyjson_doc_get_root(meta->get()), "acoustic"),
                                     ingested->materialNames, ingested->materials);
        !applied) {
        return applied;
    }
    return cookModel(out, source.guid, std::move(ingested->materials), std::move(ingested->parts),
                     std::move(ingested->toon), ingested->animation, ingested->headSkin);
}

[[nodiscard]] Result<void> cookProcMesh(Output& out, const Source& source) {
    auto doc = parseJson(source.bytes, source.path.string());
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const yyjson_val* root = yyjson_doc_get_root(doc->get());
    auto mesh = procMesh(root);
    if (!mesh) {
        return std::unexpected(mesh.error());
    }
    auto material = procMaterial(yyjson_obj_get(root, "material"));
    if (!material) {
        return std::unexpected(material.error());
    }
    const auto collision = parseJson(source.meta, "meta").and_then(collisionOf);
    if (!collision) {
        return std::unexpected(collision.error());
    }
    if (*collision) {
        if (!(*collision)->nodes.empty() || !(*collision)->materials.empty()) {
            return makeError(ErrorCode::InvalidArgument,
                             "collision: a procmesh has no nodes or named materials (set "
                             "RigidBody.material instead)");
        }
        CollisionPart part{.name = "procmesh",
                           .indices = mesh->indices,
                           .surfaces = std::vector<Guid>(mesh->indices.size() / 3)};
        part.vertices.reserve(mesh->vertices.size());
        for (const gpu::MeshVertex& v : mesh->vertices) {
            part.vertices.push_back({v.position.x, v.position.y, v.position.z});
        }
        if (auto added = addCollider(out, source.guid, (*collision)->mode, std::span(&part, 1));
            !added) {
            return added;
        }
    }
    std::vector<IngestedPart> parts;
    parts.push_back({.vertices = std::move(mesh->vertices),
                     .indices = std::move(mesh->indices),
                     .material = 0,
                     .guid = deriveGuid(source.guid, "part/0"),
                     .name = "part/0"});
    return cookModel(out, source.guid, {*material}, std::move(parts), {}, {},
                     runtime::cooked::kNoSkin);
}

[[nodiscard]] Result<void> cookScene(Output& out, const Source& source) {
    auto registry = runtime::parseSceneJson(asText(source.bytes));
    if (!registry) {
        return std::unexpected(registry.error());
    }
    registry->resource<runtime::Level>() = {}; // Set by whoever loads the scene.
    const auto meta = parseJson(source.meta, source.path.string());
    if (!meta) {
        return std::unexpected(meta.error());
    }
    auto dependencies =
        sceneDependencies(*registry, yyjson_doc_get_root(meta->get()), source.path.string());
    if (!dependencies) {
        return std::unexpected(dependencies.error());
    }
    return out.add(source.guid, {}, AssetType::Scene, runtime::writeCookedScene(*registry),
                   std::move(*dependencies));
}

/// A WAV file; the "sound" object of its meta may choose the "format" (docs/audio.md §6).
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
    keyed.bytes(*meta);
    keyed.u64(bytes->size());
    keyed.bytes(*bytes);
    std::string stem = metaPath.filename().string();
    stem.resize(std::min(stem.find('.'), stem.size()));
    return Source{.guid = *guid,
                  .name = std::move(stem),
                  .path = std::move(*path),
                  .role = *role,
                  .bytes = std::move(*bytes),
                  .meta = std::move(*meta),
                  .key = hash128(keyed.view())};
}

Result<CookRecord> cookSource(const CookOptions& options, const Source& source, CookStats& stats) {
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
        cooked = cookScene(out, source);
        break;
    case SourceKind::Texture: {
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
    case SourceKind::SoundCue:
        cooked = cookJson(out, source, AssetType::SoundCue, parseCue, runtime::writeCue,
                          [](const runtime::SoundCue& cue) { return dependenciesOf(cue); });
        break;
    case SourceKind::Music:
        cooked = cookJson(out, source, AssetType::Music, parseMusicPiece, runtime::writeMusicPiece,
                          [](const runtime::MusicPiece& piece) { return dependenciesOf(piece); });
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

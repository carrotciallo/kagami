// SPDX-License-Identifier: Apache-2.0
#include "cook_model.hpp"

#include "cook_acoustic.hpp"
#include "cook_collision.hpp"
#include "cook_mesh.hpp"
#include "cook_procmesh.hpp"
#include "cook_texture.hpp"
#include "cook_toon.hpp"
#include "ingest_gltf.hpp"
#include "json_members.hpp"

#include <kagami/animation/animation_set.hpp>
#include <kagami/core/json.hpp>
#include <kagami/core/log.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/ktx2.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::cooker {
namespace {

using runtime::cooked::AssetType;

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
    static_assert(sizeof(runtime::cooked::Material) == 488);
    for (const runtime::cooked::Material& material : model.materials) {
        for (const Guid& texture :
             {material.baseColor, material.normal, material.metalRough, material.emissiveTexture,
              material.transmissionTexture, material.thicknessTexture, material.clearcoatTexture,
              material.clearcoatRoughnessTexture, material.clearcoatNormalTexture,
              material.sheenColorTexture, material.sheenRoughnessTexture,
              material.anisotropyTexture, material.iridescenceTexture,
              material.iridescenceThicknessTexture, material.diffuseTransmissionTexture,
              material.diffuseTransmissionColorTexture, material.neuralTextureSet}) {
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
        if (!skinned && !emits) { // Each triangle of an emitter is one of its lights.
            splitLongEdges(part.vertices, part.indices);
        }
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

} // namespace

Result<void> cookGltf(Output& out, const Source& source) {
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

Result<void> cookProcMesh(Output& out, const Source& source) {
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

} // namespace kagami::cooker

// SPDX-License-Identifier: Apache-2.0
#include "cook_collision.hpp"

#include "ingest_gltf.hpp"
#include "json_members.hpp"

#include <kagami/core/log.hpp>
#include <kagami/physics/collider.hpp>

#include <cgltf.h>

#include <algorithm>
#include <array>
#include <format>
#include <optional>
#include <utility>

namespace kagami::cooker {
namespace {

[[nodiscard]] std::string_view nameOr(const char* name, std::string_view fallback) {
    return name != nullptr ? std::string_view(name) : fallback;
}

/// The physics material of each glTF material, by index.
[[nodiscard]] Result<std::vector<Guid>> surfacesOf(const cgltf_data& data,
                                                   const CollisionRecipe& recipe) {
    const std::span materials(data.materials, data.materials_count);
    std::vector<Guid> surfaces(materials.size());
    for (const CollisionRecipe::Material& entry : recipe.materials) {
        const auto named = [&entry](const cgltf_material& material) {
            return nameOr(material.name, {}) == entry.name;
        };
        const auto matches = std::ranges::count_if(materials, named);
        if (entry.name.empty() || matches != 1) {
            return makeError(
                ErrorCode::InvalidArgument,
                std::format("collision.materials.{}: {} glTF materials have this name (need one)",
                            entry.name, entry.name.empty() ? 0 : matches));
        }
        surfaces.at(static_cast<std::size_t>(std::ranges::find_if(materials, named) -
                                             materials.begin())) = entry.surface;
    }
    return surfaces;
}

/// Appends the triangles of `primitive` under the node-to-model matrix `m` (column-major).
[[nodiscard]] Result<void> append(CollisionPart& part, const cgltf_primitive& primitive,
                                  const std::array<float, 16>& m, const Guid& surface) {
    const cgltf_accessor* positions =
        cgltf_find_accessor(&primitive, cgltf_attribute_type_position, 0);
    if (positions == nullptr) {
        return makeError(ErrorCode::Unsupported,
                         std::format("node {}: a primitive without POSITION", part.name));
    }
    const auto first = static_cast<std::uint32_t>(part.vertices.size());
    part.vertices.reserve(part.vertices.size() + positions->count);
    for (cgltf_size i = 0; i < positions->count; ++i) {
        std::array<float, 3> p{};
        cgltf_accessor_read_float(positions, i, p.data(), p.size());
        part.vertices.push_back({(m[0] * p[0]) + (m[4] * p[1]) + (m[8] * p[2]) + m[12],
                                 (m[1] * p[0]) + (m[5] * p[1]) + (m[9] * p[2]) + m[13],
                                 (m[2] * p[0]) + (m[6] * p[1]) + (m[10] * p[2]) + m[14]});
    }
    const cgltf_size count =
        primitive.indices != nullptr ? primitive.indices->count : positions->count;
    if (count % 3 != 0) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("node {}: a primitive is not a triangle list", part.name));
    }
    const std::size_t begin = part.indices.size();
    part.indices.reserve(begin + count);
    for (cgltf_size i = 0; i < count; ++i) {
        const cgltf_size index =
            primitive.indices != nullptr ? cgltf_accessor_read_index(primitive.indices, i) : i;
        if (index >= positions->count) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("node {}: an index is out of range", part.name));
        }
        part.indices.push_back(first + static_cast<std::uint32_t>(index));
    }
    // A mirrored node transform turns front faces clockwise.
    const Vec3 x{m[0], m[1], m[2]};
    const Vec3 y{m[4], m[5], m[6]};
    const Vec3 z{m[8], m[9], m[10]};
    if (dot(cross(x, y), z) < 0.0F) {
        for (std::size_t i = begin; i < part.indices.size(); i += 3) {
            std::swap(part.indices[i + 1], part.indices[i + 2]);
        }
    }
    part.surfaces.insert(part.surfaces.end(), count / 3, surface);
    return {};
}

[[nodiscard]] Result<ColliderMode> modeOf(std::string_view name) {
    if (name == "mesh") {
        return ColliderMode::Mesh;
    }
    if (name == "hull") {
        return ColliderMode::Hull;
    }
    if (name == "compound") {
        return ColliderMode::Compound;
    }
    return makeError(ErrorCode::InvalidArgument,
                     std::format("collision.mode: '{}' is not mesh, hull or compound", name));
}

} // namespace

Result<CollisionRecipe> parseCollision(const yyjson_val* json) {
    Members m(json, "collision", {"mode", "nodes", "materials"});
    CollisionRecipe recipe{.nodes = std::string(m.text("nodes"))};
    const std::string_view modeName = m.text("mode");
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    const auto mode = modeOf(modeName);
    if (!mode) {
        return std::unexpected(mode.error());
    }
    recipe.mode = *mode;
    const yyjson_val* materials = yyjson_obj_get(json, "materials");
    if (materials == nullptr) {
        return recipe;
    }
    if (!yyjson_is_obj(materials)) {
        return makeError(ErrorCode::InvalidArgument, "collision.materials: expected an object");
    }
    yyjson_obj_iter iter = yyjson_obj_iter_with(materials);
    while (yyjson_val* key = yyjson_obj_iter_next(&iter)) {
        std::string name(yyjson_get_str(key), yyjson_get_len(key));
        const yyjson_val* value = yyjson_obj_iter_get_val(key);
        const auto guid = yyjson_is_str(value) ? parseGuid(yyjson_get_str(value)) : std::nullopt;
        if (!guid || guid->isNull()) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("collision.materials.{}: expected the GUID of a "
                                         "physics material",
                                         name));
        }
        recipe.materials.push_back({.name = std::move(name), .surface = *guid});
    }
    return recipe;
}

Result<std::vector<CollisionPart>> collisionParts(const cgltf_data& data,
                                                  const CollisionRecipe& recipe) {
    const auto nodes = sceneNodes(data);
    if (!nodes) {
        return std::unexpected(nodes.error());
    }
    const auto surfaces = surfacesOf(data, recipe);
    if (!surfaces) {
        return std::unexpected(surfaces.error());
    }
    std::vector<CollisionPart> parts;
    for (const cgltf_node* node : *nodes) {
        if (node->mesh == nullptr || !nameOr(node->name, {}).starts_with(recipe.nodes)) {
            continue;
        }
        std::array<float, 16> transform{};
        cgltf_node_transform_world(node, transform.data());
        CollisionPart part{
            .name = std::string(nameOr(node->name, std::to_string(cgltf_node_index(&data, node))))};
        for (const cgltf_primitive& primitive :
             std::span(node->mesh->primitives, node->mesh->primitives_count)) {
            const auto accepted =
                acceptTrianglePrimitive(primitive, std::format("collision node {}", part.name));
            if (!accepted) {
                return std::unexpected(accepted.error());
            }
            if (!*accepted) {
                continue;
            }
            const Guid surface = primitive.material != nullptr
                                     ? surfaces->at(cgltf_material_index(&data, primitive.material))
                                     : Guid{};
            if (auto added = append(part, primitive, transform, surface); !added) {
                return std::unexpected(added.error());
            }
        }
        if (!part.indices.empty()) {
            parts.push_back(std::move(part));
        }
    }
    if (parts.empty()) {
        return makeError(
            ErrorCode::InvalidArgument,
            std::format("collision.nodes: no node with triangles starts with '{}'", recipe.nodes));
    }
    return parts;
}

namespace {

/// The slot of `surface` in `slots`, added when new.
[[nodiscard]] std::uint32_t slotOf(std::vector<Guid>& slots, const Guid& surface) {
    const auto it = std::ranges::find(slots, surface);
    if (it != slots.end()) {
        return static_cast<std::uint32_t>(it - slots.begin());
    }
    slots.push_back(surface);
    return static_cast<std::uint32_t>(slots.size() - 1);
}

[[nodiscard]] Result<physics::CookedCollider> cookTriangles(std::span<const CollisionPart> parts,
                                                            std::vector<Guid>& slots) {
    std::vector<Vec3> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<std::uint32_t> triangleSlots;
    for (const CollisionPart& part : parts) {
        const auto first = static_cast<std::uint32_t>(vertices.size());
        vertices.insert(vertices.end(), part.vertices.begin(), part.vertices.end());
        for (const std::uint32_t index : part.indices) {
            indices.push_back(first + index);
        }
        for (const Guid& surface : part.surfaces) {
            triangleSlots.push_back(slotOf(slots, surface));
        }
    }
    if (slots.size() > physics::kMaxColliderSlots) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("collision: {} physics materials in one mesh, at most {} are "
                                     "allowed",
                                     slots.size(), physics::kMaxColliderSlots));
    }
    return physics::cookMeshCollider(vertices, indices, triangleSlots,
                                     static_cast<std::uint32_t>(slots.size()));
}

/// Adds the points that the triangles of `part` use to `hull`.
[[nodiscard]] Result<void> addPoints(physics::HullSource& hull, const CollisionPart& part,
                                     std::vector<Guid>& slots) {
    if (hull.points.empty()) {
        hull.slot = slotOf(slots, part.surfaces.front());
    }
    if (std::ranges::any_of(part.surfaces,
                            [&](const Guid& surface) { return surface != slots[hull.slot]; })) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("collision: a hull takes one physics material, and node {} "
                                     "adds another",
                                     part.name));
    }
    std::vector<bool> used(part.vertices.size());
    for (const std::uint32_t index : part.indices) {
        if (!used[index]) {
            used[index] = true;
            hull.points.push_back(part.vertices[index]);
        }
    }
    return {};
}

[[nodiscard]] Result<physics::CookedCollider>
cookHulls(ColliderMode mode, std::span<const CollisionPart> parts, std::vector<Guid>& slots) {
    std::vector<physics::HullSource> hulls;
    for (const CollisionPart& part : parts) {
        if (hulls.empty() || mode == ColliderMode::Compound) {
            hulls.emplace_back();
        }
        if (auto added = addPoints(hulls.back(), part, slots); !added) {
            return std::unexpected(added.error());
        }
    }
    return physics::cookHullCollider(hulls, static_cast<std::uint32_t>(slots.size()));
}

} // namespace

Result<runtime::CookedColliderFile>
cookCollision(ColliderMode mode, std::span<const CollisionPart> parts, std::string_view source) {
    runtime::CookedColliderFile out;
    auto cooked = mode == ColliderMode::Mesh ? cookTriangles(parts, out.materials)
                                             : cookHulls(mode, parts, out.materials);
    if (!cooked) {
        return std::unexpected(cooked.error());
    }
    constexpr float kReportedError = 5e-3F;
    if (cooked->hullError > kReportedError) {
        logWarn("{}: a collision hull reached its vertex limit; source points lie up to {:.4f} m "
                "outside",
                source, cooked->hullError);
    }
    out.stream = std::move(cooked->stream);
    return out;
}

Result<runtime::cooked::PhysicsMaterial> parsePhysicsMaterial(const yyjson_val* json) {
    runtime::cooked::PhysicsMaterial material;
    Members m(json, "physmat", {"friction", "restitution", "surface"});
    material.friction = m.number("friction", material.friction);
    material.restitution = m.number("restitution", material.restitution);
    const std::string_view surface = m.text("surface");
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    if (surface.size() >= material.surface.size() || surface.contains('\0')) {
        return makeError(ErrorCode::InvalidArgument,
                         "physmat.surface: a name has at most 63 bytes and no NUL");
    }
    std::ranges::copy(surface, material.surface.begin());
    if (auto valid = runtime::validatePhysicsMaterial(material); !valid) {
        return std::unexpected(valid.error());
    }
    return material;
}

} // namespace kagami::cooker

// SPDX-License-Identifier: Apache-2.0
#pragma once

// Collider and physics material cooking (docs/physics.md §3): the "collision" object of a model
// meta, the triangles it selects, and `.physmat.json` sources.

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/math.hpp>
#include <kagami/runtime/cooked_collision.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct cgltf_data; // NOLINT(readability-identifier-naming): cgltf's C type name.
struct yyjson_val; // NOLINT(readability-identifier-naming): yyjson's C type name.

namespace kagami::cooker {

/// Mesh: the triangles. Hull: one convex hull of all of them. Compound: one hull per glTF node.
enum class ColliderMode : std::uint8_t { Mesh, Hull, Compound };

/// The "collision" object of a model meta.
struct CollisionRecipe {
    struct Material {
        std::string name; ///< Of a glTF material.
        Guid surface;     ///< A physics material.
    };

    ColliderMode mode = ColliderMode::Mesh;
    std::string nodes; ///< Only nodes whose name starts with this; the render model skips those.
    std::vector<Material> materials;
};

[[nodiscard]] Result<CollisionRecipe> parseCollision(const yyjson_val* json);

/// A triangle list in model space with the physics material (or null) of each triangle.
struct CollisionPart {
    std::string name; ///< For messages.
    std::vector<Vec3> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<Guid> surfaces;
};

/// One part per node of the glTF scene that `recipe` selects.
[[nodiscard]] Result<std::vector<CollisionPart>> collisionParts(const cgltf_data& data,
                                                                const CollisionRecipe& recipe);

/// Cooks `parts` into one collider. `source` names it in messages.
[[nodiscard]] Result<runtime::CookedColliderFile>
cookCollision(ColliderMode mode, std::span<const CollisionPart> parts, std::string_view source);

/// The cooked record of a `.physmat.json` object.
[[nodiscard]] Result<runtime::cooked::PhysicsMaterial> parsePhysicsMaterial(const yyjson_val* json);

} // namespace kagami::cooker

// SPDX-License-Identifier: Apache-2.0
#pragma once

// What the viewport draws over the scene (RFC 0006 §3.4), as lines in the world.

#include "gizmo.hpp"

#include <kagami/core/guid.hpp>
#include <kagami/runtime/ecs.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace kagami::editor {

struct WorldLine {
    Vec3d a;
    Vec3d b;
    std::uint32_t color = 0xFFFFFFFFU;
};

struct ModelBox {
    Vec3 min;
    Vec3 max;
};
/// Of a model, in its own space; none while it is not loaded.
using ModelBoxes = std::function<std::optional<ModelBox>(const Guid& model)>;

/// Where a line is in the viewport; none if it is behind the camera.
[[nodiscard]] std::optional<std::pair<Vec2, Vec2>> projectLine(const ViewProjection& view, Vec3d a,
                                                               Vec3d b);

/// The box of the entity's model, or a small one around its place. In the world, turned with it.
void addBounds(std::vector<WorldLine>& lines, const runtime::Registry& scene,
               runtime::Entity entity, const ModelBoxes& boxes, std::uint32_t color);
/// The sphere around these entities, to look at. Empty when none of them has a place.
struct Sphere {
    Vec3d center;
    double radius = 0.0;
};
[[nodiscard]] std::optional<Sphere> sphereAround(const runtime::Registry& scene,
                                                 std::span<const runtime::Entity> entities,
                                                 const ModelBoxes& boxes);

/// Around the place below the camera at y = 0; wider steps from farther away.
void addGrid(std::vector<WorldLine>& lines, const ViewProjection& view);
/// The shape of a light, a fog volume, a decal, a rig or an emitter, which the image cannot show.
void addShape(std::vector<WorldLine>& lines, const runtime::Registry& scene,
              runtime::Entity entity);
/// The shape that physics sees. `boxes` are those of cooked colliders.
void addCollider(std::vector<WorldLine>& lines, const runtime::Registry& scene,
                 runtime::Entity entity, const ModelBoxes& boxes);
/// Where light goes that leaves the selected lamp or meets the selected mirror, over the mirrors
/// of the scene. Other things do not stop it.
void addLightPath(std::vector<WorldLine>& lines, const runtime::Registry& scene,
                  runtime::Entity entity);

} // namespace kagami::editor

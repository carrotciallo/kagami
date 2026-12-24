// SPDX-License-Identifier: Apache-2.0
#pragma once

// Shared pieces of the tool implementations (tools_scene.cpp, tools_layout.cpp,
// tools_view.cpp).

#include "json.hpp"

#include <kagami/agent_mcp/session.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <array>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace kagami::agent_mcp {

/// Parsed arguments of one tools/call; `args` is always a JSON object.
struct Session::ToolCall {
    yyjson_val* args = nullptr;
};

[[nodiscard]] inline ToolOutput toolError(std::string_view message) {
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_strncpy(doc.get(), root, "error", message.data(), message.size());
    return ToolOutput{.json = json::write(doc.get(), root), .isError = true};
}

[[nodiscard]] inline ToolOutput toolResult(yyjson_mut_doc* doc, yyjson_mut_val* root) {
    return ToolOutput{.json = json::write(doc, root)};
}

/// `{"id": <entity>}`, or the command's error.
[[nodiscard]] inline ToolOutput idResult(const Result<runtime::CommandResult>& result) {
    if (!result) {
        return toolError(result.error().message);
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_uint(doc.get(), root, "id", result->entity.packed());
    return toolResult(doc.get(), root);
}

/// The live entity an integer JSON value names (packed generational handle), if any.
[[nodiscard]] inline std::optional<runtime::Entity> entityOf(yyjson_val const* value,
                                                             const runtime::Registry& registry) {
    if (!yyjson_is_uint(value)) {
        return std::nullopt;
    }
    const runtime::Entity entity = runtime::entityFromPacked(yyjson_get_uint(value));
    return registry.alive(entity) ? std::optional(entity) : std::nullopt;
}

/// The live entity named by argument `key`, if any.
[[nodiscard]] inline std::optional<runtime::Entity>
readId(yyjson_val const* args, const runtime::Registry& registry, const char* key = "id") {
    return entityOf(yyjson_obj_get(args, key), registry);
}

/// The live entity that an integer JSON value (its id) or string (its unique name) names.
[[nodiscard]] Result<runtime::Entity> entityNamed(yyjson_val const* value,
                                                  const runtime::Registry& registry);

/// `base` with the fields given in `value` (scene-file form of struct `info`) replaced.
template <typename T>
[[nodiscard]] Result<T> readStruct(const reflect::TypeInfo& info, yyjson_val const* value, T base) {
    if (!yyjson_is_obj(value)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{} must be a JSON object", info.name));
    }
    auto read = runtime::readStructJson(info, json::write(value),
                                        std::as_writable_bytes(std::span(&base, 1)));
    if (!read) {
        return std::unexpected(std::move(read.error()));
    }
    return base;
}

/// readStruct() for components whose entities may be given by id or name (tools_physics.cpp).
[[nodiscard]] Result<runtime::Joint> readJoint(const runtime::Registry& registry,
                                               yyjson_val const* value, const runtime::Joint& base);
[[nodiscard]] Result<runtime::IkTarget> readIkTarget(const runtime::Registry& registry,
                                                     yyjson_val const* value,
                                                     const runtime::IkTarget& base);
[[nodiscard]] Result<runtime::CameraRig> readCameraRig(const runtime::Registry& registry,
                                                       yyjson_val const* value,
                                                       const runtime::CameraRig& base);
/// Gives `joint` the frames that hold its entities where they are now, from `frame`: {"anchor",
/// "axis", "normal"} in world space.
[[nodiscard]] Result<void> placeJoint(const runtime::Registry& registry, yyjson_val* frame,
                                      runtime::Joint& joint);

/// An entity's extent: a box in its local frame (scale applied, its Transform's rotation not).
struct LocalBox {
    Vec3 center;
    Vec3 halfExtents;
    Quat rotation; ///< Turns the box about its center in that frame.
    /// Above 0 for spheres and capsules: the shape is a segment along the box's Y of half-length
    /// halfExtents.y - radius, swept by this radius, which keeps rotated bounds tight.
    float radius = 0.0F;
};

/// From its RigidBody shape, else its Model's asset bounds; none without either.
[[nodiscard]] std::optional<LocalBox> localBox(const runtime::World& world, runtime::Entity entity,
                                               const runtime::AssetLibrary& assets);

/// World-space AABB (min, max) of `box` under `transform`'s position and rotation.
[[nodiscard]] std::pair<Vec3d, Vec3d> worldBounds(const LocalBox& box,
                                                  const runtime::Transform& transform);

} // namespace kagami::agent_mcp

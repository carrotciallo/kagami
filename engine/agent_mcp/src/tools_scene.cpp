// SPDX-License-Identifier: Apache-2.0
// Scene tools: describe, transactions, entity and light edits, camera.
#include "tools.hpp"

#include <kagami/core/color.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>

namespace kagami::agent_mcp {
namespace {

constexpr double kDegrees = kPiD / 180.0;
constexpr Vec3 kForward{0.0F, 0.0F, -1.0F};

/// Intrinsic yaw (Y) * pitch (X) * roll (Z), all in degrees.
[[nodiscard]] Quat fromEulerDegrees(const std::array<double, 3>& deg) {
    const auto angle = [](double d) {
        return static_cast<float>(std::remainder(d, 360.0) * kDegrees);
    };
    return normalize(quatFromAxisAngle({0.0F, 1.0F, 0.0F}, angle(deg[1])) *
                     quatFromAxisAngle({1.0F, 0.0F, 0.0F}, angle(deg[0])) *
                     quatFromAxisAngle({0.0F, 0.0F, 1.0F}, angle(deg[2])));
}

/// Rotation whose -Z axis points along `direction`, with no roll.
[[nodiscard]] Quat lookRotation(const Vec3d& direction) {
    const double yaw = std::atan2(-direction.x, -direction.z);
    const double pitch = std::atan2(direction.y, std::hypot(direction.x, direction.z));
    return normalize(quatFromAxisAngle({0.0F, 1.0F, 0.0F}, static_cast<float>(yaw)) *
                     quatFromAxisAngle({1.0F, 0.0F, 0.0F}, static_cast<float>(pitch)));
}

/// rotation_deg or rotation (unit quaternion) if present; an error message if malformed.
[[nodiscard]] std::optional<std::string> readRotation(yyjson_val* args, Quat& out) {
    const bool hasDeg = yyjson_obj_get(args, "rotation_deg") != nullptr;
    const bool hasQuat = yyjson_obj_get(args, "rotation") != nullptr;
    if (hasDeg && hasQuat) {
        return "give either rotation_deg or rotation, not both";
    }
    if (hasDeg) {
        const auto deg = json::numbers<3>(args, "rotation_deg");
        if (!deg) {
            return "rotation_deg must be [pitch, yaw, roll] in degrees";
        }
        out = fromEulerDegrees(*deg);
    }
    if (hasQuat) {
        const auto q = json::numbers<4>(args, "rotation");
        if (!q) {
            return "rotation must be a quaternion [x, y, z, w]";
        }
        out = Quat{static_cast<float>((*q)[0]), static_cast<float>((*q)[1]),
                   static_cast<float>((*q)[2]), static_cast<float>((*q)[3])};
    }
    return std::nullopt;
}

/// Entity ids are packed generational handles (generation << 32 | index).
[[nodiscard]] std::optional<runtime::Entity> readId(yyjson_val const* args) {
    yyjson_val const* v = yyjson_obj_get(args, "id");
    if (!yyjson_is_uint(v)) {
        return std::nullopt;
    }
    return runtime::entityFromPacked(yyjson_get_uint(v));
}

[[nodiscard]] Vec3d toVec3d(const std::array<double, 3>& a) {
    return {a[0], a[1], a[2]};
}

[[nodiscard]] std::string_view lightTypeName(runtime::LightKind kind) {
    switch (kind) {
    case runtime::LightKind::Directional:
        return "directional";
    case runtime::LightKind::Spot:
        return "spot";
    case runtime::LightKind::Rect:
        return "rect";
    }
    return {};
}

[[nodiscard]] std::string_view lightUnit(runtime::LightKind kind) {
    switch (kind) {
    case runtime::LightKind::Directional:
        return "lx";
    case runtime::LightKind::Spot:
        return "cd";
    case runtime::LightKind::Rect:
        return "nits";
    }
    return {};
}

/// World-space AABB of an asset under a transform.
void addWorldBounds(yyjson_mut_doc* doc, yyjson_mut_val* obj, const runtime::Asset& asset,
                    const runtime::Transform& t) {
    Vec3d lo{std::numeric_limits<double>::max(), std::numeric_limits<double>::max(),
             std::numeric_limits<double>::max()};
    Vec3d hi{-lo.x, -lo.y, -lo.z};
    for (std::uint32_t corner = 0; corner < 8; ++corner) {
        const Vec3 local{(corner & 1U) != 0 ? asset.boundsMax.x : asset.boundsMin.x,
                         (corner & 2U) != 0 ? asset.boundsMax.y : asset.boundsMin.y,
                         (corner & 4U) != 0 ? asset.boundsMax.z : asset.boundsMin.z};
        const Vec3 r =
            rotate(t.rotation, Vec3{local.x * t.scale.x, local.y * t.scale.y, local.z * t.scale.z});
        const Vec3d p = t.position + Vec3d{r.x, r.y, r.z};
        lo = Vec3d{std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = Vec3d{std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    yyjson_mut_obj_add_val(doc, obj, "world_bounds_min", json::vec3(doc, lo));
    yyjson_mut_obj_add_val(doc, obj, "world_bounds_max", json::vec3(doc, hi));
}

[[nodiscard]] yyjson_mut_val* lightJson(yyjson_mut_doc* doc, const runtime::Light& light) {
    yyjson_mut_val* obj = yyjson_mut_obj(doc);
    const std::string_view type = lightTypeName(light.kind);
    const std::string_view unit = lightUnit(light.kind);
    yyjson_mut_obj_add_strn(doc, obj, "type", type.data(), type.size());
    yyjson_mut_obj_add_real(doc, obj, "intensity", light.intensity);
    yyjson_mut_obj_add_strn(doc, obj, "unit", unit.data(), unit.size());
    yyjson_mut_obj_add_val(doc, obj, "color",
                           json::array(doc, {light.color.x, light.color.y, light.color.z}));
    if (light.kind == runtime::LightKind::Spot) {
        yyjson_mut_obj_add_real(doc, obj, "inner_cone_deg", light.innerCone / kDegrees);
        yyjson_mut_obj_add_real(doc, obj, "outer_cone_deg", light.outerCone / kDegrees);
    }
    if (light.kind == runtime::LightKind::Rect) {
        yyjson_mut_obj_add_val(doc, obj, "size", json::array(doc, {light.size.x, light.size.y}));
    }
    return obj;
}

/// Describes a placed entity (one with a Transform).
[[nodiscard]] yyjson_mut_val* entityJson(yyjson_mut_doc* doc, const runtime::Registry& registry,
                                         runtime::Entity e, const runtime::AssetLibrary& assets) {
    const runtime::Transform& t = *registry.get<runtime::Transform>(e);
    const std::string_view name = runtime::nameOf(registry, e);
    yyjson_mut_val* obj = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, obj, "id", e.packed());
    yyjson_mut_obj_add_strncpy(doc, obj, "name", name.data(), name.size());
    yyjson_mut_obj_add_val(doc, obj, "position", json::vec3(doc, t.position));
    yyjson_mut_obj_add_val(doc, obj, "rotation", json::quat(doc, t.rotation));
    yyjson_mut_obj_add_val(doc, obj, "forward", json::vec3(doc, rotate(t.rotation, kForward)));
    yyjson_mut_obj_add_val(doc, obj, "scale", json::vec3(doc, t.scale));
    if (const auto* model = registry.get<runtime::Model>(e); model != nullptr) {
        if (const auto index = assets.find(model->asset)) {
            const runtime::Asset& asset = assets.at(*index);
            yyjson_mut_obj_add_strncpy(doc, obj, "asset", asset.name.data(), asset.name.size());
            addWorldBounds(doc, obj, asset, t);
        }
    }
    if (const auto* light = registry.get<runtime::Light>(e); light != nullptr) {
        yyjson_mut_obj_add_val(doc, obj, "light", lightJson(doc, *light));
    }
    if (const auto* spin = registry.get<runtime::Spin>(e); spin != nullptr) {
        yyjson_mut_val* value = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_val(doc, value, "axis", json::vec3(doc, spin->axis));
        yyjson_mut_obj_add_real(doc, value, "rad_per_s", spin->radiansPerSecond);
        yyjson_mut_obj_add_val(doc, obj, "spin", value);
    }
    return obj;
}

[[nodiscard]] ToolOutput entityResult(const Result<runtime::CommandResult>& result) {
    if (!result) {
        return toolError(result.error().message);
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_uint(doc.get(), root, "id", result->entity.packed());
    return toolResult(doc.get(), root);
}

[[nodiscard]] ToolOutput okResult() {
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_bool(doc.get(), root, "ok", true);
    return toolResult(doc.get(), root);
}

} // namespace

ToolOutput Session::callTool(std::string_view name, std::string_view argumentsJson) {
    const json::Doc parsed = json::parse(argumentsJson);
    yyjson_val* args = parsed ? yyjson_doc_get_root(parsed.get()) : nullptr;
    if (!yyjson_is_obj(args)) {
        return toolError("arguments must be a JSON object");
    }
    std::string tool(name);
    std::ranges::replace(tool, '.', '_'); // docs/prototype.md §3.4 spells tools with dots.
    const ToolCall call{.args = args};
    if (tool == "scene_describe") {
        return describe();
    }
    if (tool == "txn_begin" || tool == "txn_commit" || tool == "txn_rollback") {
        return transaction(tool);
    }
    if (tool == "entity_spawn") {
        return spawn(call);
    }
    if (tool == "entity_remove") {
        return remove(call);
    }
    if (tool == "entity_set_transform") {
        return setTransform(call);
    }
    if (tool == "light_set") {
        return setLight(call);
    }
    if (tool == "view_set_camera") {
        return setCamera(call);
    }
    if (tool == "view_capture") {
        return capture(call);
    }
    if (tool == "view_pick") {
        return pick(call);
    }
    return toolError("unknown tool: " + tool);
}

ToolOutput Session::describe() const {
    const runtime::World& world = *targets_.world;
    const runtime::Camera& sceneCamera = world.camera();
    const Vec3& sky = world.environment().radiance;
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_obj_add_uint(d, root, "tick", world.tickIndex());
    yyjson_mut_obj_add_bool(d, root, "transaction_open", world.transactionOpen());
    yyjson_mut_val* units = yyjson_mut_obj(d);
    yyjson_mut_obj_add_str(d, units, "length", "m");
    yyjson_mut_obj_add_str(d, units, "rotation", "unit quaternion [x,y,z,w]");
    yyjson_mut_obj_add_str(d, units, "axes", "right-handed, +Y up, -Z forward");
    yyjson_mut_obj_add_str(d, units, "luminance", "cd/m2 (nits), linear Rec.2020");
    yyjson_mut_obj_add_val(d, root, "units", units);

    yyjson_mut_val* camera = yyjson_mut_obj(d);
    yyjson_mut_obj_add_val(d, camera, "position", json::vec3(d, sceneCamera.position));
    yyjson_mut_obj_add_val(d, camera, "rotation", json::quat(d, sceneCamera.rotation));
    yyjson_mut_obj_add_val(d, camera, "forward",
                           json::vec3(d, rotate(sceneCamera.rotation, kForward)));
    yyjson_mut_obj_add_real(d, camera, "vertical_fov_deg", sceneCamera.verticalFov / kDegrees);
    yyjson_mut_obj_add_real(d, camera, "ev100", sceneCamera.ev100);
    yyjson_mut_obj_add_val(d, root, "camera", camera);
    yyjson_mut_obj_add_val(d, root, "environment_nits", json::array(d, {sky.x, sky.y, sky.z}));

    yyjson_mut_val* assets = yyjson_mut_arr(d);
    for (const runtime::Asset& asset : targets_.assets->assets()) {
        yyjson_mut_val* obj = yyjson_mut_arr_add_obj(d, assets);
        yyjson_mut_obj_add_strncpy(d, obj, "name", asset.name.data(), asset.name.size());
        yyjson_mut_obj_add_val(d, obj, "bounds_min", json::vec3(d, asset.boundsMin));
        yyjson_mut_obj_add_val(d, obj, "bounds_max", json::vec3(d, asset.boundsMax));
    }
    yyjson_mut_obj_add_val(d, root, "assets", assets);
    yyjson_mut_val* entities = yyjson_mut_arr(d);
    const runtime::Registry& registry = world.registry();
    for (const runtime::Entity entity : registry.entities()) {
        if (registry.get<runtime::Transform>(entity) != nullptr) {
            yyjson_mut_arr_append(entities, entityJson(d, registry, entity, *targets_.assets));
        }
    }
    yyjson_mut_obj_add_val(d, root, "entities", entities);
    return toolResult(d, root);
}

ToolOutput Session::transaction(std::string_view name) const {
    runtime::World& world = *targets_.world;
    Result<void> result;
    if (name == "txn_begin") {
        result = world.begin();
    } else if (name == "txn_commit") {
        result = world.commit();
    } else {
        result = world.rollback();
    }
    return result ? okResult() : toolError(result.error().message);
}

ToolOutput Session::spawn(const ToolCall& call) const {
    const auto assetName = json::string(call.args, "asset");
    const auto position = json::numbers<3>(call.args, "position");
    if (!assetName || !position) {
        return toolError("entity_spawn needs asset (string) and position [x, y, z]");
    }
    const auto asset = targets_.assets->find(*assetName);
    if (!asset) {
        return toolError("unknown asset: " + std::string(*assetName));
    }
    std::string entityName(*assetName);
    if (yyjson_obj_get(call.args, "name") != nullptr) {
        const auto name = json::string(call.args, "name");
        if (!name) {
            return toolError("name must be a string");
        }
        entityName = std::string(*name);
    }
    runtime::SpawnEntity command{.name = std::move(entityName),
                                 .model = targets_.assets->at(*asset).guid,
                                 .transform = {.position = toVec3d(*position)}};
    if (auto error = readRotation(call.args, command.transform.rotation)) {
        return toolError(*error);
    }
    float scale = 1.0F;
    if (yyjson_obj_get(call.args, "scale") != nullptr) {
        const auto s = json::number(call.args, "scale");
        if (!s) {
            return toolError("scale must be a number");
        }
        scale = static_cast<float>(*s);
    }
    command.transform.scale = Vec3{scale, scale, scale};
    return entityResult(targets_.world->apply(command));
}

ToolOutput Session::remove(const ToolCall& call) const {
    const auto id = readId(call.args);
    if (!id) {
        return toolError("entity_remove needs an integer id");
    }
    return entityResult(targets_.world->apply(runtime::RemoveEntity{.entity = *id}));
}

ToolOutput Session::setTransform(const ToolCall& call) const {
    const auto id = readId(call.args);
    if (!id) {
        return toolError("entity_set_transform needs an integer id");
    }
    const auto* current = targets_.world->registry().get<runtime::Transform>(*id);
    if (current == nullptr) {
        return toolError("no entity with that id");
    }
    runtime::Transform transform = *current;
    if (yyjson_obj_get(call.args, "position") != nullptr) {
        const auto position = json::numbers<3>(call.args, "position");
        if (!position) {
            return toolError("position must be [x, y, z] in meters");
        }
        transform.position = toVec3d(*position);
    }
    if (auto error = readRotation(call.args, transform.rotation)) {
        return toolError(*error);
    }
    if (yyjson_obj_get(call.args, "scale") != nullptr) {
        const auto scale = json::number(call.args, "scale");
        if (!scale) {
            return toolError("scale must be a number");
        }
        const auto s = static_cast<float>(*scale);
        transform.scale = Vec3{s, s, s};
    }
    return entityResult(
        targets_.world->apply(runtime::SetTransform{.entity = *id, .transform = transform}));
}

ToolOutput Session::setLight(const ToolCall& call) const {
    const auto id = readId(call.args);
    const auto intensity = json::number(call.args, "intensity");
    const auto unit = json::string(call.args, "unit");
    if (!id || !intensity || !unit) {
        return toolError("light_set needs an integer id, intensity and unit");
    }
    const auto* found = targets_.world->registry().get<runtime::Light>(*id);
    if (found == nullptr) {
        return toolError("no light entity with that id");
    }
    const runtime::Light& light = *found;
    double native = *intensity;
    if (light.kind == runtime::LightKind::Spot && *unit == "lm") {
        native = light.outerCone >= kPi
                     ? color::pointLightCandelaFromLumens(*intensity)
                     : color::spotLightCandelaFromLumens(*intensity, light.outerCone);
    } else if (*unit != lightUnit(light.kind)) {
        return toolError("unit " + std::string(*unit) + " does not apply to a " +
                         std::string(lightTypeName(light.kind)) + " light");
    }
    runtime::SetLight command{.entity = *id, .intensity = static_cast<float>(native)};
    if (yyjson_obj_get(call.args, "color") != nullptr) {
        const auto rgb = json::numbers<3>(call.args, "color");
        if (!rgb) {
            return toolError("color must be [r, g, b] (linear Rec.2020)");
        }
        command.color = Vec3{static_cast<float>((*rgb)[0]), static_cast<float>((*rgb)[1]),
                             static_cast<float>((*rgb)[2])};
    }
    return entityResult(targets_.world->apply(command));
}

ToolOutput Session::setCamera(const ToolCall& call) const {
    runtime::Camera camera = targets_.world->camera();
    if (yyjson_obj_get(call.args, "position") != nullptr) {
        const auto position = json::numbers<3>(call.args, "position");
        if (!position) {
            return toolError("position must be [x, y, z] in meters");
        }
        camera.position = toVec3d(*position);
    }
    if (yyjson_obj_get(call.args, "look_at") != nullptr) {
        const auto target = json::numbers<3>(call.args, "look_at");
        const Vec3d direction = target ? toVec3d(*target) - camera.position : Vec3d{};
        if (!target || std::hypot(direction.x, direction.y, direction.z) < 1e-6) {
            return toolError("look_at must be a point [x, y, z] away from the camera");
        }
        if (yyjson_obj_get(call.args, "rotation_deg") != nullptr ||
            yyjson_obj_get(call.args, "rotation") != nullptr) {
            return toolError("give look_at or a rotation, not both");
        }
        camera.rotation = lookRotation(direction);
    } else if (auto error = readRotation(call.args, camera.rotation)) {
        return toolError(*error);
    }
    if (yyjson_obj_get(call.args, "vertical_fov_deg") != nullptr) {
        const auto fov = json::number(call.args, "vertical_fov_deg");
        if (!fov) {
            return toolError("vertical_fov_deg must be a number");
        }
        camera.verticalFov = static_cast<float>(*fov * kDegrees);
    }
    if (yyjson_obj_get(call.args, "ev100") != nullptr) {
        const auto ev = json::number(call.args, "ev100");
        if (!ev) {
            return toolError("ev100 must be a number");
        }
        camera.ev100 = static_cast<float>(*ev);
    }
    const auto result = targets_.world->apply(runtime::SetCamera{.camera = camera});
    return result ? okResult() : toolError(result.error().message);
}

} // namespace kagami::agent_mcp

// SPDX-License-Identifier: Apache-2.0
// Geometric queries, contact events and joint arguments (docs/physics.md §7.3).
#include "tools.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <initializer_list>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::agent_mcp {
namespace {

/// query_overlap reports bodies penetrated deeper than this, meters.
constexpr float kOverlapTolerance = 0.01F;
constexpr std::size_t kMaxContacts = 256;
constexpr std::size_t kMaxIgnored = 256;

[[nodiscard]] Vec3d toVec3d(const std::array<double, 3>& v) {
    return {v[0], v[1], v[2]};
}

[[nodiscard]] Vec3d toVec3d(const Vec3& v) {
    return {v.x, v.y, v.z};
}

[[nodiscard]] Vec3 toVec3(const std::array<double, 3>& v) {
    return {static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2])};
}

/// The unit vector along `v`, or none when it is (nearly) zero or not finite.
[[nodiscard]] std::optional<Vec3> direction(const std::array<double, 3>& v) {
    const double length = std::hypot(v[0], v[1], v[2]);
    if (length < 1e-9 || !std::isfinite(length)) {
        return std::nullopt;
    }
    return toVec3({v[0] / length, v[1] / length, v[2] / length});
}

[[nodiscard]] bool inRange(const std::array<double, 3>& v) {
    return std::ranges::all_of(v, [](double x) { return std::abs(x) <= physics::kMaxCoordinate; });
}

/// Whether every member of `object` is one of `keys`.
[[nodiscard]] bool onlyHas(yyjson_val const* object, std::initializer_list<std::string_view> keys) {
    std::size_t index = 0;
    std::size_t count = 0;
    yyjson_val const* key = nullptr;
    yyjson_val const* value = nullptr;
    yyjson_obj_foreach(object, index, count, key, value) {
        if (!std::ranges::contains(keys,
                                   std::string_view(yyjson_get_str(key), yyjson_get_len(key)))) {
            return false;
        }
    }
    return true;
}

/// The optional `rotation` argument, normalized.
[[nodiscard]] Result<Quat> readRotation(yyjson_val* args) {
    if (yyjson_obj_get(args, "rotation") == nullptr) {
        return Quat{};
    }
    const auto q = json::numbers<4>(args, "rotation");
    const double norm =
        q ? std::hypot(std::hypot((*q)[0], (*q)[1]), std::hypot((*q)[2], (*q)[3])) : 0.0;
    if (!q || norm < 1e-6 || !std::isfinite(norm)) {
        return makeError(ErrorCode::InvalidArgument,
                         "rotation must be a non-zero quaternion [x, y, z, w]");
    }
    return Quat{static_cast<float>((*q)[0] / norm), static_cast<float>((*q)[1] / norm),
                static_cast<float>((*q)[2] / norm), static_cast<float>((*q)[3] / norm)};
}

/// The optional `filter` argument.
struct Filter {
    physics::QueryFilter options; ///< But for `ignore`.
    std::vector<std::uint64_t> ignored;

    [[nodiscard]] physics::QueryFilter get() const {
        physics::QueryFilter out = options;
        out.ignore = ignored;
        return out;
    }
};

[[nodiscard]] Result<Filter> readFilter(yyjson_val const* args, const runtime::Registry& registry) {
    Filter out;
    yyjson_val const* filter = yyjson_obj_get(args, "filter");
    if (filter == nullptr) {
        return out;
    }
    const auto flag = [filter](const char* key, bool& value) {
        yyjson_val const* given = yyjson_obj_get(filter, key);
        value = given != nullptr ? yyjson_get_bool(given) : value;
        return given == nullptr || yyjson_is_bool(given);
    };
    yyjson_val const* groups = yyjson_obj_get(filter, "groups");
    yyjson_val const* ignore = yyjson_obj_get(filter, "ignore");
    if (!yyjson_is_obj(filter) || !onlyHas(filter, {"groups", "sensors", "characters", "ignore"}) ||
        !flag("sensors", out.options.sensors) || !flag("characters", out.options.characters) ||
        (groups != nullptr &&
         (!yyjson_is_uint(groups) || yyjson_get_uint(groups) > physics::kAllGroups)) ||
        (ignore != nullptr && (!yyjson_is_arr(ignore) || yyjson_arr_size(ignore) > kMaxIgnored))) {
        return makeError(ErrorCode::InvalidArgument,
                         "filter needs groups in [0, 32767], booleans sensors and characters, and "
                         "an array ignore of at most 256 entities, and nothing else");
    }
    if (groups != nullptr) {
        out.options.groups = static_cast<std::uint32_t>(yyjson_get_uint(groups));
    }
    for (std::size_t i = 0; i < yyjson_arr_size(ignore); ++i) {
        const auto entity = entityNamed(yyjson_arr_get(ignore, i), registry);
        if (!entity) {
            return std::unexpected(entity.error());
        }
        out.ignored.push_back(entity->packed());
    }
    return out;
}

void addName(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key,
             const runtime::Registry& registry, runtime::Entity entity) {
    const std::string_view name = runtime::nameOf(registry, entity);
    yyjson_mut_obj_add_strncpy(doc, obj, key, name.data(), name.size());
}

void addSurface(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key,
                const runtime::World& world, const Guid& material) {
    const std::string_view name =
        world.library() != nullptr ? world.library()->surfaceName(material) : "";
    if (!name.empty()) {
        yyjson_mut_obj_add_strncpy(doc, obj, key, name.data(), name.size());
    }
}

[[nodiscard]] ToolOutput hitResult(const runtime::World& world,
                                   const Result<std::optional<physics::QueryHit>>& cast) {
    if (!cast) {
        return toolError(cast.error().message);
    }
    const std::optional<physics::QueryHit>& hit = *cast;
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_obj_add_bool(d, root, "hit", hit.has_value());
    if (hit) {
        yyjson_mut_obj_add_uint(d, root, "id", hit->user);
        addName(d, root, "name", world.registry(), runtime::entityFromPacked(hit->user));
        yyjson_mut_obj_add_val(d, root, "position", json::vec3(d, hit->position));
        yyjson_mut_obj_add_val(d, root, "normal", json::vec3(d, hit->normal));
        yyjson_mut_obj_add_real(d, root, "distance", hit->distance);
        addSurface(d, root, "surface", world, hit->material);
    }
    return toolResult(d, root);
}

/// A unit vector at a right angle to unit `axis`.
[[nodiscard]] Vec3 perpendicular(const Vec3& axis) {
    const Vec3 other = std::abs(axis.x) < 0.9F ? Vec3{1.0F, 0.0F, 0.0F} : Vec3{0.0F, 1.0F, 0.0F};
    return normalize(cross(cross(axis, other), axis));
}

} // namespace

Result<runtime::Entity> entityNamed(yyjson_val const* value, const runtime::Registry& registry) {
    if (!yyjson_is_str(value)) {
        const auto entity = entityOf(value, registry);
        return entity ? Result<runtime::Entity>(*entity)
                      : makeError(ErrorCode::NotFound, "no live entity with that id");
    }
    const std::string_view name(yyjson_get_str(value), yyjson_get_len(value));
    runtime::Entity found;
    for (const runtime::Entity entity : registry.entities()) {
        if (name.empty() || runtime::nameOf(registry, entity) != name) {
            continue;
        }
        if (found.isValid()) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("several entities are named '{}'; use an id", name));
        }
        found = entity;
    }
    return found.isValid()
               ? Result<runtime::Entity>(found)
               : makeError(ErrorCode::NotFound, std::format("no entity named '{}'", name));
}

namespace {

/// `value` merged over `base`, a component of the type `info` that names other entities: by id or
/// by unique name, 0 for none.
template <typename T>
[[nodiscard]] Result<T> readReferring(const runtime::Registry& registry,
                                      const reflect::TypeInfo& info, yyjson_val const* value,
                                      T base) {
    if (!yyjson_is_obj(value)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{} must be a JSON object", info.name));
    }
    // readStruct() takes scene ids, of which there are none here.
    const json::MutDoc rest = json::makeDoc();
    yyjson_mut_val* fields = yyjson_val_mut_copy(rest.get(), value);
    for (const reflect::FieldInfo& field : info.fields) {
        const std::string key(field.name);
        yyjson_val const* named = yyjson_obj_get(value, key.c_str());
        if (field.kind != reflect::FieldKind::Entity || named == nullptr) {
            continue;
        }
        yyjson_mut_obj_remove_key(fields, key.c_str());
        runtime::Entity entity;
        if (!yyjson_is_uint(named) || yyjson_get_uint(named) != 0) {
            const auto found = entityNamed(named, registry);
            if (!found) {
                return makeError(found.error().code,
                                 std::format("{}.{}: {}", info.name, key, found.error().message));
            }
            entity = *found;
        }
        std::memcpy(std::as_writable_bytes(std::span(&base, 1)).subspan(field.offset).data(),
                    &entity, sizeof(entity));
    }
    const auto read = json::read(json::write(rest.get(), fields));
    return read ? readStruct(info, yyjson_doc_get_root(read->get()), base)
                : std::unexpected(read.error());
}

} // namespace

Result<runtime::Joint> readJoint(const runtime::Registry& registry, yyjson_val const* value,
                                 const runtime::Joint& base) {
    return readReferring(registry, runtime::reflection::kJointInfo, value, base);
}

Result<runtime::IkTarget> readIkTarget(const runtime::Registry& registry, yyjson_val const* value,
                                       const runtime::IkTarget& base) {
    return readReferring(registry, runtime::reflection::kIkTargetInfo, value, base);
}

Result<runtime::CameraRig> readCameraRig(const runtime::Registry& registry, yyjson_val const* value,
                                         const runtime::CameraRig& base) {
    return readReferring(registry, runtime::reflection::kCameraRigInfo, value, base);
}

Result<void> placeJoint(const runtime::Registry& registry, yyjson_val* frame,
                        runtime::Joint& joint) {
    const auto anchor = json::numbers<3>(frame, "anchor");
    const auto given = [frame](const char* key, const Vec3& otherwise) -> std::optional<Vec3> {
        if (yyjson_obj_get(frame, key) == nullptr) {
            return otherwise;
        }
        const auto v = json::numbers<3>(frame, key);
        return v ? direction(*v) : std::nullopt;
    };
    const auto axis = given("axis", {0.0F, 1.0F, 0.0F});
    const auto normal = axis ? given("normal", perpendicular(*axis)) : std::nullopt;
    if (!anchor || !inRange(*anchor) || !normal || !onlyHas(frame, {"anchor", "axis", "normal"})) {
        return makeError(ErrorCode::InvalidArgument,
                         "joint_frame needs an anchor [x, y, z] within 1e9 m, may have a non-zero "
                         "axis and normal, and nothing else");
    }
    const auto place = [&](runtime::Entity entity, Vec3d& at, Vec3& along, Vec3& zero) {
        const auto* transform = registry.get<runtime::Transform>(entity);
        if (transform == nullptr) { // World space, which single precision would round.
            at = toVec3d(*anchor);
            along = *axis;
            zero = *normal;
            return;
        }
        const Quat back = conjugate(transform->rotation);
        const Vec3d lever = toVec3d(*anchor) - transform->position;
        at = toVec3d(rotate(back, toVec3({lever.x, lever.y, lever.z})));
        along = rotate(back, *axis);
        zero = rotate(back, *normal);
    };
    place(joint.a, joint.anchorA, joint.axisA, joint.normalA);
    place(joint.b, joint.anchorB, joint.axisB, joint.normalB);
    return {};
}

ToolOutput Session::raycast(const ToolCall& call) const {
    const auto origin = json::numbers<3>(call.args, "origin");
    const auto way = json::numbers<3>(call.args, "direction");
    const auto unit = way ? direction(*way) : std::nullopt;
    const double maxDistance = json::number(call.args, "max_distance").value_or(1000.0);
    if (!origin || !unit || maxDistance <= 0.0 || maxDistance > 1e6) {
        return toolError("query_raycast needs origin [x, y, z], a non-zero direction [x, y, z] "
                         "and max_distance in (0, 1e6] meters");
    }
    const runtime::World& world = *targets_.world;
    const auto filter = readFilter(call.args, world.registry());
    if (!filter) {
        return toolError(filter.error().message);
    }
    return hitResult(
        world, world.physicsWorld().castRay(toVec3d(*origin), *unit, maxDistance, filter->get()));
}

ToolOutput Session::sweep(const ToolCall& call) const {
    const auto origin = json::numbers<3>(call.args, "origin");
    const auto displacement = json::numbers<3>(call.args, "displacement");
    if (!origin || !displacement || !inRange(*displacement)) {
        return toolError("query_sweep needs a shape, origin [x, y, z] and displacement [x, y, z] "
                         "up to 1e9 m");
    }
    const runtime::World& world = *targets_.world;
    const auto shape = readStruct(runtime::reflection::kRigidBodyInfo,
                                  yyjson_obj_get(call.args, "shape"), runtime::RigidBody{})
                           .and_then(runtime::queryShape);
    const auto rotation = readRotation(call.args);
    const auto filter = readFilter(call.args, world.registry());
    if (!shape) {
        return toolError(shape.error().message);
    }
    if (!rotation || !filter) {
        return toolError(!rotation ? rotation.error().message : filter.error().message);
    }
    return hitResult(world, world.physicsWorld().castShape(
                                *shape, {.position = toVec3d(*origin), .rotation = *rotation},
                                toVec3(*displacement), filter->get()));
}

ToolOutput Session::findPath(const ToolCall& call) const {
    const auto from = json::numbers<3>(call.args, "from");
    const auto to = json::numbers<3>(call.args, "to");
    if (!from || !to || !inRange(*from) || !inRange(*to)) {
        return toolError("query_path needs from [x, y, z] and to [x, y, z] up to 1e9 m");
    }
    const runtime::World& world = *targets_.world;
    if (world.registry().resource<runtime::Navigation>().active == 0) {
        return toolError("the world has no navigation mesh: navigation_set {active: 1} makes one");
    }
    const auto path = world.findPath(toVec3d(*from), toVec3d(*to));
    if (!path) {
        return toolError("from or to is not near walkable ground");
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_obj_add_bool(d, root, "reached", path->reached);
    yyjson_mut_val* points = yyjson_mut_obj_add_arr(d, root, "points");
    double length = 0.0;
    Vec3d last = toVec3d(*from);
    for (const Vec3d& point : path->points) {
        yyjson_mut_arr_append(points, json::vec3(d, point));
        length += std::hypot(point.x - last.x, point.y - last.y, point.z - last.z);
        last = point;
    }
    yyjson_mut_obj_add_real(d, root, "length", length);
    return toolResult(d, root);
}

ToolOutput Session::overlap(const ToolCall& call) const {
    const auto center = json::numbers<3>(call.args, "center");
    const auto half = json::numbers<3>(call.args, "half_extents");
    const auto inRange = [](double h) { return h > 0.0 && h <= 1e5; };
    if (!center || !half || !std::ranges::all_of(*half, inRange)) {
        return toolError("query_overlap needs center [x, y, z] and half_extents [x, y, z] in "
                         "(0, 1e5] meters");
    }
    const runtime::World& world = *targets_.world;
    const auto rotation = readRotation(call.args);
    const auto filter = readFilter(call.args, world.registry());
    if (!rotation || !filter) {
        return toolError(!rotation ? rotation.error().message : filter.error().message);
    }
    const auto found = world.overlapShape({.halfExtents = toVec3(*half)},
                                          {.position = toVec3d(*center), .rotation = *rotation},
                                          kOverlapTolerance, filter->get());
    if (!found) {
        return toolError(found.error().message);
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_val* list = yyjson_mut_arr(doc.get());
    for (const runtime::Entity entity : *found) {
        yyjson_mut_val* item = yyjson_mut_arr_add_obj(doc.get(), list);
        yyjson_mut_obj_add_uint(doc.get(), item, "id", entity.packed());
        addName(doc.get(), item, "name", world.registry(), entity);
    }
    yyjson_mut_obj_add_val(doc.get(), root, "entities", list);
    return toolResult(doc.get(), root);
}

ToolOutput Session::contacts(const ToolCall& call) const {
    const runtime::World& world = *targets_.world;
    std::optional<std::uint64_t> only;
    if (yyjson_val const* id = yyjson_obj_get(call.args, "id"); id != nullptr) {
        const auto entity = entityNamed(id, world.registry());
        if (!entity) {
            return toolError(entity.error().message);
        }
        only = entity->packed();
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_val* list = yyjson_mut_arr(d);
    std::size_t total = 0;
    for (const physics::ContactEvent& event : world.contacts()) {
        if ((only && event.a != *only && event.b != *only) || ++total > kMaxContacts) {
            continue;
        }
        yyjson_mut_val* item = yyjson_mut_arr_add_obj(d, list);
        yyjson_mut_obj_add_uint(d, item, "a", event.a);
        addName(d, item, "name_a", world.registry(), runtime::entityFromPacked(event.a));
        yyjson_mut_obj_add_uint(d, item, "b", event.b);
        addName(d, item, "name_b", world.registry(), runtime::entityFromPacked(event.b));
        const std::string_view phase = runtime::nameOf(event.phase);
        yyjson_mut_obj_add_strncpy(d, item, "phase", phase.data(), phase.size());
        yyjson_mut_obj_add_bool(d, item, "sensor", event.sensor);
        if (event.phase == physics::ContactPhase::Exit) {
            continue;
        }
        yyjson_mut_obj_add_val(d, item, "position", json::vec3(d, event.point));
        yyjson_mut_obj_add_val(d, item, "normal", json::vec3(d, event.normal));
        yyjson_mut_obj_add_real(d, item, "impulse", event.impulse);
        addSurface(d, item, "surface_a", world, event.materialA);
        addSurface(d, item, "surface_b", world, event.materialB);
    }
    yyjson_mut_obj_add_uint(d, root, "tick", world.tickIndex());
    yyjson_mut_obj_add_uint(d, root, "total", total);
    yyjson_mut_obj_add_val(d, root, "contacts", list);
    return toolResult(d, root);
}

} // namespace kagami::agent_mcp

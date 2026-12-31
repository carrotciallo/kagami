// SPDX-License-Identifier: Apache-2.0
// The physics functions of the `kagami` script table (docs/physics.md §7.2). Handlers run before
// the physics step: they see the bodies, characters and contacts as the last tick left them.
#include "navigate.hpp"
#include "physics_sync.hpp"
#include "script_host.hpp"
#include "script_values.hpp"

#include <lua.h>
#include <lualib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace kagami::runtime {
namespace {

/// Safepoints of a ray, besides one per kBodiesPerStep bodies of the world. The bodies that the
/// query visits would be fairer, but their number depends on how the broad phase came about, which
/// a replay does not reproduce. Measured (release build): a safepoint takes 3.5 ns, and a ray
/// 45 safepoints in an empty world and up to 2,500 among 10,000 bodies it grazes.
constexpr std::uint64_t kRaySteps = 100;
constexpr std::uint64_t kBodiesPerStep = 4;
constexpr std::size_t kEntitiesPerStep = 16;
/// Sweeps and overlaps, compared with rays.
constexpr std::uint64_t kShapeWeight = 2;
/// Of each body that overlaps: the exact test and its sorting.
constexpr std::uint64_t kOverlapSteps = 200;
constexpr std::size_t kMaxOverlaps = 64;
/// Of a path. A search visits up to 8192 polygons, and a mesh that is not up to date is brought up
/// to date first; a replay does not reproduce when that happens.
constexpr std::uint64_t kPathSteps = 50'000;
constexpr std::size_t kMaxIgnored = 64;
/// N·s, and m from the entity: keeps the arithmetic of the step finite.
constexpr double kMaxImpulse = 1e9;
constexpr double kMaxLever = 1e4;
/// A placement may sink this far into a body before kagami.overlap reports it, m.
constexpr float kOverlapTolerance = 0.001F;

[[nodiscard]] Vec3 toVec3(const Vec3d& v) {
    return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)};
}

/// The optional filter {groups, sensors, characters, ignore = id or {ids}} at `index`.
class FilterArgument {
public:
    FilterArgument(lua_State* state, int index) {
        if (lua_isnoneornil(state, index)) {
            return;
        }
        if (!lua_istable(state, index)) {
            luaL_error(state, "a query filter is a table");
        }
        lua_pushnil(state);
        while (lua_next(state, index) != 0) {
            std::size_t length = 0;
            const char* text =
                lua_type(state, -2) == LUA_TSTRING ? lua_tolstring(state, -2, &length) : "";
            const std::string_view key(text, length);
            const int value = lua_absindex(state, -1);
            if (key == "groups") {
                const double groups = luaL_checknumber(state, value);
                if (groups < 0.0 || groups > physics::kAllGroups ||
                    std::trunc(groups) != groups) { // True for NaN.
                    luaL_error(state, "groups must be an integer in [0, %d]",
                               static_cast<int>(physics::kAllGroups));
                }
                filter_.groups = static_cast<std::uint32_t>(groups);
            } else if (key == "sensors") {
                filter_.sensors = luaL_checkboolean(state, value) != 0;
            } else if (key == "characters") {
                filter_.characters = luaL_checkboolean(state, value) != 0;
            } else if (key == "ignore") {
                readIgnored(state, value);
            } else {
                luaL_error(state, "a query filter has groups, sensors, characters and ignore");
            }
            lua_pop(state, 1);
        }
    }

    [[nodiscard]] physics::QueryFilter filter() const {
        physics::QueryFilter out = filter_;
        out.ignore = std::span(ignored_).first(count_);
        return out;
    }

private:
    void readIgnored(lua_State* state, int value) {
        if (!lua_istable(state, value)) {
            ignored_[0] = entityArgument(state, value).packed();
            count_ = 1;
            return;
        }
        count_ = static_cast<std::size_t>(lua_objlen(state, value));
        if (count_ > ignored_.size()) {
            luaL_error(state, "a query ignores at most %d entities", static_cast<int>(kMaxIgnored));
        }
        for (std::size_t i = 0; i < count_; ++i) {
            lua_rawgeti(state, value, static_cast<int>(i) + 1);
            ignored_.at(i) = entityArgument(state, lua_absindex(state, -1)).packed();
            lua_pop(state, 1);
        }
    }

    physics::QueryFilter filter_;
    std::array<std::uint64_t, kMaxIgnored> ignored_{};
    std::size_t count_ = 0;
};

/// A box, sphere or capsule, given by those fields of a RigidBody.
[[nodiscard]] physics::ShapeDesc shapeArgument(lua_State* state, int index) {
    RigidBody body;
    if (const auto error = readStruct(state, index, reflection::kRigidBodyInfo,
                                      std::as_writable_bytes(std::span(&body, 1)))) {
        luaL_error(state, "%s", error->c_str());
    }
    const auto shape = queryShape(body);
    if (!shape) {
        luaL_error(state, "%s", shape.error().message.c_str());
    }
    return *shape;
}

void setNumber(lua_State* state, const char* field, double value) {
    lua_pushnumber(state, value);
    lua_setfield(state, -2, field);
}

void setText(lua_State* state, const char* field, std::string_view value) {
    lua_pushlstring(state, value.data(), value.size());
    lua_setfield(state, -2, field);
}

void pushVector(lua_State* state, const Vec3d& v) {
    lua_createtable(state, 3, 0);
    int i = 0;
    for (const double value : {v.x, v.y, v.z}) {
        lua_pushnumber(state, value);
        lua_rawseti(state, -2, ++i);
    }
}

void setVector(lua_State* state, const char* field, const Vec3d& v) {
    pushVector(state, v);
    lua_setfield(state, -2, field);
}

void setVector(lua_State* state, const char* field, const Vec3& v) {
    setVector(state, field, Vec3d{v.x, v.y, v.z});
}

} // namespace

void ScriptHost::chargeQuery(lua_State* state, std::uint64_t weight) const {
    charge(state, weight * (kRaySteps + (world_->physics->world.bodyCount() / kBodiesPerStep)));
}

void ScriptHost::setSurface(lua_State* state, const Guid& material) const {
    if (world_->physics->library == nullptr) {
        return;
    }
    if (const std::string_view name = world_->physics->library->surfaceName(material);
        !name.empty()) {
        setText(state, "surface", name);
    }
}

void ScriptHost::pushHit(lua_State* state,
                         const Result<std::optional<physics::QueryHit>>& hit) const {
    if (!hit) {
        luaL_error(state, "%s", hit.error().message.c_str());
    }
    if (!*hit) {
        lua_pushnil(state);
        return;
    }
    const physics::QueryHit& found = **hit;
    lua_createtable(state, 0, 5);
    setNumber(state, "id", static_cast<double>(found.user));
    setVector(state, "position", found.position);
    setVector(state, "normal", found.normal);
    setNumber(state, "distance", found.distance);
    setSurface(state, found.material);
}

int ScriptHost::luaRaycast(lua_State* state) {
    const ScriptHost& host = hostOf(state);
    const Vec3d origin = vectorArgument(state, 1, "origin");
    const Vec3d direction = vectorArgument(state, 2, "direction");
    const double distance = luaL_checknumber(state, 3);
    const FilterArgument filter(state, 4);
    host.chargeQuery(state, 1);
    const double length = std::hypot(direction.x, direction.y, direction.z);
    if (length < 1e-9) {
        luaL_error(state, "direction must not be zero");
    }
    const Vec3 unit = toVec3({direction.x / length, direction.y / length, direction.z / length});
    host.pushHit(state,
                 host.world_->physics->world.castRay(origin, unit, distance, filter.filter()));
    return 1;
}

int ScriptHost::luaSweep(lua_State* state) {
    const ScriptHost& host = hostOf(state);
    const physics::ShapeDesc shape = shapeArgument(state, 1);
    const Vec3d origin = vectorArgument(state, 2, "origin");
    const Vec3d displacement = vectorArgument(state, 3, "displacement");
    const FilterArgument filter(state, 4);
    host.chargeQuery(state, kShapeWeight);
    host.pushHit(state, host.world_->physics->world.castShape(
                            shape, {.position = origin}, toVec3(displacement), filter.filter()));
    return 1;
}

int ScriptHost::luaOverlap(lua_State* state) {
    const ScriptHost& host = hostOf(state);
    const physics::ShapeDesc shape = shapeArgument(state, 1);
    const Vec3d position = vectorArgument(state, 2, "position");
    const FilterArgument filter(state, 3);
    host.chargeQuery(state, kShapeWeight);
    std::array<std::uint64_t, kMaxOverlaps> users{};
    const auto total = host.world_->physics->world.overlapShape(
        shape, {.position = position}, kOverlapTolerance, filter.filter(), users);
    if (!total) {
        luaL_error(state, "%s", total.error().message.c_str());
    }
    charge(state, *total * kOverlapSteps);
    const auto found = std::span(users).first(std::min<std::size_t>(*total, users.size()));
    lua_createtable(state, static_cast<int>(found.size()), 0);
    int i = 0;
    for (const std::uint64_t user : found) {
        lua_pushnumber(state, static_cast<double>(user));
        lua_rawseti(state, -2, ++i);
    }
    return 1;
}

void ScriptHost::pushContact(lua_State* state, const physics::ContactEvent& event,
                             std::uint64_t self) const {
    const bool first = event.a == self;
    const Vec3& n = event.normal; // From a to b.
    lua_createtable(state, 0, 8);
    setNumber(state, "id", static_cast<double>(first ? event.b : event.a));
    setText(state, "phase", nameOf(event.phase));
    lua_pushboolean(state, event.sensor ? 1 : 0);
    lua_setfield(state, -2, "sensor");
    setVector(state, "position", event.point);
    setVector(state, "normal", first ? n : Vec3{-n.x, -n.y, -n.z});
    setNumber(state, "impulse", event.impulse);
    setSurface(state, first ? event.materialB : event.materialA);
}

int ScriptHost::luaContacts(lua_State* state) {
    const ScriptHost& host = hostOf(state);
    const std::uint64_t self = entityArgument(state, 1).packed();
    const std::span<const physics::ContactEvent> events = host.world_->physics->world.contacts();
    charge(state, 1 + (events.size() / kBodiesPerStep));
    lua_newtable(state);
    int count = 0;
    for (const physics::ContactEvent& event : events) {
        if (event.a != self && event.b != self) {
            continue;
        }
        charge(state, 1);
        host.pushContact(state, event, self);
        lua_rawseti(state, -2, ++count);
    }
    return 1;
}

int ScriptHost::luaCharacter(lua_State* state) {
    const ScriptHost& host = hostOf(state);
    const Entity entity = entityArgument(state, 1);
    charge(state, 1);
    const auto character = characterStateOf(*host.world_->physics, *host.world_->registry, entity);
    if (!character) {
        lua_pushnil(state);
        return 1;
    }
    lua_createtable(state, 0, 6);
    setText(state, "ground", nameOf(character->ground));
    if (character->groundEntity.isValid()) {
        setNumber(state, "groundId", static_cast<double>(character->groundEntity.packed()));
    }
    setVector(state, "groundNormal", character->groundNormal);
    setVector(state, "velocity", character->velocity);
    setNumber(state, "halfHeight", character->halfHeight);
    host.setSurface(state, character->groundMaterial);
    return 1;
}

int ScriptHost::luaFindPath(lua_State* state) {
    const ScriptHost& host = hostOf(state);
    const Vec3d from = vectorArgument(state, 1, "from");
    const Vec3d to = vectorArgument(state, 2, "to");
    charge(state, kPathSteps);
    const auto path =
        host.world_->navigator->findPath(*host.world_->registry, *host.world_->physics, from, to);
    if (!path) {
        lua_pushnil(state);
        return 1;
    }
    lua_createtable(state, static_cast<int>(path->points.size()), 0);
    int i = 0;
    for (const Vec3d& point : path->points) {
        pushVector(state, point);
        lua_rawseti(state, -2, ++i);
    }
    lua_pushboolean(state, path->reached ? 1 : 0);
    return 2;
}

int ScriptHost::luaImpulse(lua_State* state) {
    ScriptHost& host = hostOf(state);
    const Entity entity = entityArgument(state, 1);
    const Vec3d impulse = vectorArgument(state, 2, "impulse");
    std::optional<Vec3d> point;
    if (!lua_isnoneornil(state, 3)) {
        point = vectorArgument(state, 3, "point");
    }
    charge(state, 1);
    const auto* body = host.world_->registry->get<RigidBody>(entity);
    if (body == nullptr || body->motion != MotionType::Dynamic) {
        luaL_error(state, "impulses need an entity with a Dynamic RigidBody");
    }
    if (std::hypot(impulse.x, impulse.y, impulse.z) > kMaxImpulse) {
        luaL_error(state, "an impulse is at most 1e9 N s");
    }
    if (point) {
        const Vec3d center =
            host.world_->physics->world.bodyState(bodyOf(*host.world_->physics, entity))
                .pose.position;
        if (std::hypot(point->x - center.x, point->y - center.y, point->z - center.z) > kMaxLever) {
            luaL_error(state, "an impulse acts within 10 km of the entity");
        }
    }
    host.impulses_.push_back({.entity = entity, .impulse = toVec3(impulse), .point = point});
    return 0;
}

int ScriptHost::luaAngularImpulse(lua_State* state) {
    ScriptHost& host = hostOf(state);
    const Entity entity = entityArgument(state, 1);
    const Vec3d impulse = vectorArgument(state, 2, "angular impulse");
    charge(state, 1);
    const auto* body = host.world_->registry->get<RigidBody>(entity);
    if (body == nullptr || body->motion != MotionType::Dynamic) {
        luaL_error(state, "angular impulses need a Dynamic RigidBody");
    }
    if (std::hypot(impulse.x, impulse.y, impulse.z) > kMaxImpulse) {
        luaL_error(state, "an angular impulse is at most 1e9 N m s");
    }
    host.bodyActions_.emplace_back(AngularImpulse{entity, toVec3(impulse)});
    return 0;
}

int ScriptHost::luaBodyVelocity(lua_State* state) {
    const ScriptHost& host = hostOf(state);
    const Entity entity = entityArgument(state, 1);
    charge(state, 1);
    if (host.world_->registry->get<RigidBody>(entity) == nullptr) {
        luaL_error(state, "body_velocity needs a RigidBody");
    }
    const auto& physics = *host.world_->physics;
    const physics::BodyState body = physics.world.bodyState(bodyOf(physics, entity));
    lua_createtable(state, 0, 2);
    setVector(state, "linear", body.linearVelocity);
    setVector(state, "angular", body.angularVelocity);
    return 1;
}

bool ScriptHost::bodyPoseTaken(lua_State* state, Entity entity, bool includeTeleports) const {
    charge(state, 1 + bodyActions_.size() + writes_.size());
    for (const auto& action : bodyActions_) {
        const auto* turn = std::get_if<BodyRotation>(&action);
        const auto* form = std::get_if<BodyForm>(&action);
        if ((turn != nullptr && turn->entity == entity) ||
            (form != nullptr && form->entity == entity)) {
            return true;
        }
    }
    return includeTeleports && std::ranges::any_of(writes_, [entity](const Write& write) {
               return write.teleport && write.entity == entity;
           });
}

bool ScriptHost::bodyPlacementClear(lua_State* state, Entity entity, const RigidBody& body,
                                    const physics::Pose& pose) const {
    const auto& physics = *world_->physics;
    const std::array ignored{entity.packed()};
    const physics::QueryFilter filter{.groups = body.collidesWith, .ignore = ignored};
    chargeQuery(state, kShapeWeight);
    // Match the tolerance of resting contacts; their shallow penetration is resolved next tick.
    constexpr float kBodyPlacementTolerance = 0.02F;
    const auto overlaps = physics.world.overlapShape(shapeOf(physics, body), pose,
                                                     kBodyPlacementTolerance, filter, {});
    if (!overlaps) {
        luaL_error(state, "%s", overlaps.error().message.c_str());
    }
    charge(state, *overlaps * kOverlapSteps);
    return *overlaps == 0;
}

int ScriptHost::luaTurnBody(lua_State* state) {
    ScriptHost& host = hostOf(state);
    const Entity entity = entityArgument(state, 1);
    const double yaw = luaL_checknumber(state, 2);
    if (!std::isfinite(yaw) || std::abs(yaw) > 0.1) {
        luaL_error(state, "turn_body needs a yaw of at most 0.1 radians per call");
    }
    const auto* component = host.world_->registry->get<RigidBody>(entity);
    if (component == nullptr || component->motion != MotionType::Dynamic) {
        luaL_error(state, "turn_body needs a Dynamic RigidBody");
    }
    if (host.bodyPoseTaken(state, entity)) {
        luaL_error(state, "only one pose change per body per handler");
    }
    const auto& physics = *host.world_->physics;
    auto body = physics.world.bodyState(bodyOf(physics, entity));
    const Quat delta{0, static_cast<float>(std::sin(yaw * 0.5)), 0,
                     static_cast<float>(std::cos(yaw * 0.5))};
    body.pose.rotation = normalize(delta * body.pose.rotation);
    const bool clear = host.bodyPlacementClear(state, entity, *component, body.pose);
    if (clear) {
        host.bodyActions_.emplace_back(BodyRotation{entity, delta});
    }
    lua_pushboolean(state, clear ? 1 : 0);
    return 1;
}

int ScriptHost::luaCopyBodyForm(lua_State* state) {
    ScriptHost& host = hostOf(state);
    const Entity entity = entityArgument(state, 1);
    const Entity source = entityArgument(state, 2);
    const Registry& registry = *host.world_->registry;
    const auto* current = registry.get<RigidBody>(entity);
    const auto* form = registry.get<RigidBody>(source);
    const auto* model = registry.get<Model>(source);
    const auto* targetModel = registry.get<Model>(entity);
    if (current == nullptr || current->motion != MotionType::Dynamic || form == nullptr ||
        model == nullptr || targetModel == nullptr) {
        luaL_error(state, "copy_body_form needs a dynamic target and two modeled rigid bodies");
    }
    if (registry.get<Animator>(entity) != nullptr ||
        registry.get<AnimationGraph>(entity) != nullptr) {
        luaL_error(state, "copy_body_form needs an unanimated target");
    }
    if (host.bodyPoseTaken(state, entity)) {
        luaL_error(state, "only one pose change per body per handler");
    }
    RigidBody replacement = *current;
    replacement.shape = form->shape;
    replacement.halfExtents = form->halfExtents;
    replacement.radius = form->radius;
    replacement.halfHeight = form->halfHeight;
    replacement.collider = form->collider;
    replacement.shapeScale = form->shapeScale;
    replacement.offset = form->offset;
    replacement.offsetRotation = form->offsetRotation;
    replacement.density = form->density;
    replacement.friction = form->friction;
    const auto& physics = *host.world_->physics;
    if (const auto loaded = loadRigidBody(physics.library, replacement); !loaded) {
        luaL_error(state, "%s", loaded.error().message.c_str());
    }
    const auto body = physics.world.bodyState(bodyOf(physics, entity));
    const bool clear = host.bodyPlacementClear(state, entity, replacement, body.pose);
    if (clear) {
        // Recreating the body also rebuilds its joints, which scans the registry.
        charge(state, 1 + (registry.slotCount() / kEntitiesPerStep));
        Model changed = *targetModel;
        changed.asset = model->asset;
        host.bodyActions_.emplace_back(BodyForm{entity, replacement, changed});
    }
    lua_pushboolean(state, clear ? 1 : 0);
    return 1;
}

} // namespace kagami::runtime

// SPDX-License-Identifier: Apache-2.0
// Luau access to the entities of the world and to messages between their scripts
// (docs/gameplay.md §3, §4). Everything applies when the handler returns.
#include "script_host.hpp"
#include "script_values.hpp"
#include "structure.hpp"
#include "validation.hpp"

#include <lua.h>
#include <lualib.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::runtime {
namespace {

constexpr std::size_t kMaxSpawns = 64; ///< Per handler.
constexpr int kMaxKept = 64;           ///< Entities that outlive a level.
/// Entities per safepoint of a walk over the world.
constexpr std::size_t kEntitiesPerStep = 16;

[[nodiscard]] std::string textArgument(lua_State* state, int index) {
    std::size_t length = 0;
    const char* text = luaL_checklstring(state, index, &length);
    return {text, length};
}

/// An array of up to 8 numbers; the other values are 0.
[[nodiscard]] ScriptState stateArgument(lua_State* state, int index) {
    ScriptState out{};
    if (!lua_istable(state, index) ||
        static_cast<std::size_t>(lua_objlen(state, index)) > out.values.size()) {
        luaL_error(state, "state is an array of at most %d numbers",
                   static_cast<int>(out.values.size()));
    }
    for (int i = 0; i < lua_objlen(state, index); ++i) {
        lua_rawgeti(state, index, i + 1);
        out.values.at(static_cast<std::size_t>(i)) = luaL_checknumber(state, -1);
        lua_pop(state, 1);
    }
    return out;
}

/// The Transform at `index` with the fields it leaves out from `base`, validated.
[[nodiscard]] Transform transformArgument(lua_State* state, int index, Transform base) {
    const reflect::TypeInfo& type = *kComponents[kComponentId<Transform>].info;
    std::array<std::byte, sizeof(Transform)> bytes{};
    std::memcpy(bytes.data(), &base, sizeof(base));
    if (const auto error = readStruct(state, index, type, bytes)) {
        luaL_error(state, "%s", error->c_str());
    }
    std::memcpy(&base, bytes.data(), sizeof(base));
    const auto placed = validated(base);
    if (!placed) {
        luaL_error(state, "%s", placed.error().message.c_str());
    }
    return *placed;
}

} // namespace

int ScriptHost::luaFindEntity(lua_State* state) {
    const ScriptHost& host = hostOf(state);
    const std::string name = textArgument(state, 1);
    const Registry& registry = *host.world_->registry;
    charge(state, 1 + (registry.slotCount() / kEntitiesPerStep));
    for (const Entity entity : registry.entities()) {
        if (nameOf(registry, entity) == name) {
            lua_pushnumber(state, static_cast<double>(entity.packed()));
            return 1;
        }
    }
    lua_pushnil(state);
    return 1;
}

int ScriptHost::luaSpawn(lua_State* state) {
    ScriptHost& host = hostOf(state);
    const std::optional<Guid> guid = parseGuid(luaL_checkstring(state, 1));
    if (!guid) {
        luaL_error(state, "a prefab is named by its GUID");
    }
    Spawn spawn{.command = {.prefab = *guid}};
    if (!lua_isnoneornil(state, 2)) {
        readMembers(state, 2, "spawn options are a table", [&](std::string_view key, int value) {
            if (key == "position") {
                spawn.command.position = vectorArgument(state, value, "position");
            } else if (key == "rotation") {
                lua_createtable(state, 0, 1);
                lua_pushvalue(state, value);
                lua_setfield(state, -2, "rotation");
                spawn.command.rotation = transformArgument(state, lua_gettop(state), {}).rotation;
                lua_pop(state, 1);
            } else if (key == "name") {
                spawn.command.name = textArgument(state, value);
            } else if (key == "state") {
                spawn.command.state = stateArgument(state, value);
            } else {
                luaL_error(state, "a spawn has position, rotation, name and state");
            }
        });
    }
    if (host.spawns_.size() == kMaxSpawns) {
        luaL_error(state, "a handler spawns at most %d prefabs per call",
                   static_cast<int>(kMaxSpawns));
    }
    const ScriptWorld& world = *host.world_;
    if (world.physics->library == nullptr) {
        luaL_error(state, "this world has no simulation library for prefabs");
    }
    const auto prefab = world.physics->library->prefab(*guid);
    if (!prefab) {
        luaL_error(state, "%s", prefab.error().message.c_str());
    }
    spawn.prefab = *prefab;
    PrefabLoad pending;
    for (const Spawn& other : host.spawns_) {
        pending += loadOf(*other.prefab);
    }
    if (std::ranges::any_of(host.writes_,
                            [](const Write& w) { return w.component == kComponentId<Light>; })) {
        for (const Entity entity : world.registry->entities()) {
            const std::byte* light = host.current(entity, kComponentId<Light>);
            if (light == nullptr) {
                continue;
            }
            Light value;
            std::memcpy(&value, light, sizeof(Light));
            const auto* committed = world.registry->get<Light>(entity);
            if (value.kind == LightKind::Sun &&
                (committed == nullptr || committed->kind != LightKind::Sun)) {
                ++pending.suns;
            }
        }
    }
    // Validation and the limits walk over the world, and the commit creates the entities.
    charge(state, 1 + ((world.registry->slotCount() + pending.entities) / kEntitiesPerStep) +
                      spawn.prefab->size());
    if (const auto valid =
            validateSpawn(*world.registry, *world.physics, *spawn.prefab, spawn.command, pending);
        !valid) {
        luaL_error(state, "%s", valid.error().message.c_str());
    }
    spawn.first = world.registry->upcoming(static_cast<std::uint32_t>(pending.entities));
    lua_pushnumber(state, static_cast<double>(spawn.first.packed()));
    host.spawns_.push_back(std::move(spawn));
    return 1;
}

int ScriptHost::luaRemove(lua_State* state) {
    ScriptHost& host = hostOf(state);
    const Entity entity = entityArgument(state, 1);
    const Registry& registry = *host.world_->registry;
    // Removing an entity walks over the joints.
    charge(state, 1 + (registry.slotCount() / kEntitiesPerStep));
    if (!registry.alive(entity)) {
        luaL_error(state, "no entity with that id");
    }
    host.removals_.push_back(entity);
    return 0;
}

int ScriptHost::luaTeleport(lua_State* state) {
    ScriptHost& host = hostOf(state);
    const Entity entity = entityArgument(state, 1);
    charge(state, 1 + host.writes_.size()); // current() scans the pending writes.
    const std::byte* current = host.current(entity, kComponentId<Transform>);
    if (current == nullptr) {
        luaL_error(state, "entity has no Transform");
    }
    Transform base;
    std::memcpy(&base, current, sizeof(base));
    const Transform placed = transformArgument(state, 2, base);
    if (!host.bodyActions_.empty() && host.bodyPoseTaken(state, entity, false)) {
        luaL_error(state, "a teleport cannot be combined with a body turn or form change");
    }
    // Reads of this handler see the new place.
    const std::span<const std::byte> bytes = std::as_bytes(std::span(&placed, 1));
    host.writes_.push_back({.entity = entity,
                            .component = kComponentId<Transform>,
                            .offset = host.writeBytes_.size(),
                            .teleport = true});
    host.writeBytes_.insert(host.writeBytes_.end(), bytes.begin(), bytes.end());
    return 0;
}

int ScriptHost::luaSend(lua_State* state) {
    ScriptHost& host = hostOf(state);
    const ScriptWorld& world = *host.world_;
    Message message{
        .to = entityArgument(state, 1), .from = host.self_, .name = textArgument(state, 2)};
    double delay = 0.0;
    if (!lua_isnoneornil(state, 3)) {
        readMembers(state, 3, "message options are a table", [&](std::string_view key, int value) {
            if (key == "value") {
                message.value = luaL_checknumber(state, value);
            } else if (key == "delay") {
                delay = luaL_checknumber(state, value);
            } else {
                luaL_error(state, "a message has value and delay");
            }
        });
    }
    // Queueing moves the messages behind it.
    charge(state, 1 + ((world.messages->size() + host.sends_) / kEntitiesPerStep));
    if (!host.scripted(message.to)) {
        luaL_error(state, "no entity with that id and a Script");
    }
    if (const auto valid = validateMessage(message); !valid) {
        luaL_error(state, "%s", valid.error().message.c_str());
    }
    const auto ticks = delayTicks(delay);
    if (!ticks) {
        luaL_error(state, "%s", ticks.error().message.c_str());
    }
    if (world.messages->size() + host.sends_ >= kMaxMessages) {
        luaL_error(state, "a world holds at most %d messages", static_cast<int>(kMaxMessages));
    }
    message.tick = world.tick + std::max<std::uint64_t>(*ticks, 1); // Never in this tick.
    host.messages_.emplace_back(std::move(message));
    ++host.sends_;
    return 0;
}

int ScriptHost::luaCancel(lua_State* state) {
    ScriptHost& host = hostOf(state);
    Cancel cancel{.to = entityArgument(state, 1), .name = textArgument(state, 2)};
    charge(state, 1 + ((host.world_->messages->size() + host.sends_) / kEntitiesPerStep));
    host.messages_.emplace_back(std::move(cancel));
    return 0;
}

int ScriptHost::luaLoadLevel(lua_State* state) {
    ScriptHost& host = hostOf(state);
    const ScriptWorld& world = *host.world_;
    const std::optional<Guid> guid = parseGuid(luaL_checkstring(state, 1));
    if (!guid || world.physics->library == nullptr || !world.physics->library->isScene(*guid)) {
        luaL_error(state, "a level is named by the GUID of a cooked scene");
    }
    LoadLevel level{.scene = *guid};
    if (!lua_isnoneornil(state, 2)) {
        readMembers(state, 2, "level options are a table", [&](std::string_view key, int value) {
            if (key != "keep" || !lua_istable(state, value) ||
                lua_objlen(state, value) > kMaxKept) {
                luaL_error(state, "a level has keep, a list of at most %d entities", kMaxKept);
            }
            for (int i = 1; i <= lua_objlen(state, value); ++i) {
                lua_rawgeti(state, value, i);
                level.keep.push_back(entityArgument(state, lua_gettop(state)));
                lua_pop(state, 1);
                if (!world.registry->alive(level.keep.back())) {
                    luaL_error(state, "no entity with that id");
                }
            }
        });
    }
    host.level_ = std::move(level);
    return 0;
}

} // namespace kagami::runtime

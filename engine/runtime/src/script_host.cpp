// SPDX-License-Identifier: Apache-2.0
#include "script_host.hpp"

#include "animate.hpp"
#include "camera.hpp"
#include "navigate.hpp"
#include "physics_sync.hpp"
#include "script_values.hpp"
#include "sequence.hpp"
#include "soundtrack.hpp"
#include "structure.hpp"
#include "validation.hpp"

#include <kagami/core/assert.hpp>

#include <lua.h>
#include <luacode.h>
#include <lualib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <iterator>
#include <limits>
#include <memory>
#include <ranges>
#include <span>
#include <string_view>

namespace kagami::runtime {
namespace {

/// Validates (and normalizes) a script write of component `id` held in `bytes`.
template <typename T>
[[nodiscard]] Result<void> check(std::byte* bytes, auto&& validate) {
    T value{};
    std::memcpy(&value, bytes, sizeof(T));
    auto valid = validate(value);
    if (!valid) {
        return std::unexpected(valid.error());
    }
    if constexpr (std::is_same_v<std::remove_cvref_t<decltype(*valid)>, T>) {
        std::memcpy(bytes, &*valid, sizeof(T));
    }
    return {};
}

/// Whether `next` is `joint` but for its motor and spring.
[[nodiscard]] bool sameButMotor(Joint joint, const Joint& next) {
    joint.motor = next.motor;
    joint.motorTarget = next.motorTarget;
    joint.motorLimit = next.motorLimit;
    joint.frequency = next.frequency;
    joint.damping = next.damping;
    BinaryWriter a;
    BinaryWriter b;
    write(a, joint);
    write(b, next);
    return std::ranges::equal(a.view(), b.view());
}

[[nodiscard]] std::uint32_t componentArgument(lua_State* state, int index) {
    const char* name = luaL_checkstring(state, index);
    const std::uint32_t id = componentNamed(name);
    if (id == kNoTypeId) {
        luaL_error(state, "no component named '%s'", name);
    }
    return id;
}

} // namespace

std::uint32_t componentNamed(std::string_view name) noexcept {
    for (std::uint32_t id = 0; id < kComponentCount; ++id) {
        if (kComponents[id].info->name == name) {
            return id;
        }
    }
    return kNoTypeId;
}

bool writable(std::uint32_t id) noexcept {
    return id == kComponentId<Transform> || id == kComponentId<Light> || id == kComponentId<Spin> ||
           id == kComponentId<CharacterInput> || id == kComponentId<ScriptState> ||
           id == kComponentId<Joint> || id == kComponentId<Animator> ||
           id == kComponentId<AudioSource> || id == kComponentId<IkTarget> ||
           id == kComponentId<FootIk> || id == kComponentId<VirtualCamera> ||
           id == kComponentId<CameraRig> || id == kComponentId<Sequence> ||
           id == kComponentId<NavBlocker> || id == kComponentId<NavAgent>;
}

Result<void> validateWrite(const Registry& registry, Entity entity, std::uint32_t id,
                           std::byte* bytes) {
    if (id == kComponentId<Transform>) {
        if (!placeable(registry, entity)) {
            return makeError(ErrorCode::InvalidArgument,
                             "scripts move only kinematic bodies and entities without physics");
        }
        return check<Transform>(bytes, [](const Transform& t) { return validated(t); });
    }
    if (id == kComponentId<Light>) {
        // luaSet checks the one-Sun rule: it needs this handler's pending writes.
        return check<Light>(bytes, [](const Light& l) { return validateLight(l); });
    }
    if (id == kComponentId<Spin>) {
        return check<Spin>(bytes, [](const Spin& s) { return validateSpin(s); });
    }
    if (id == kComponentId<CharacterInput>) {
        return check<CharacterInput>(
            bytes, [](const CharacterInput& i) { return validateCharacterInput(i); });
    }
    if (id == kComponentId<Joint>) {
        return check<Joint>(bytes, [&](const Joint& joint) -> Result<void> {
            if (!sameButMotor(*registry.get<Joint>(entity), joint)) {
                return makeError(ErrorCode::InvalidArgument,
                                 "scripts change only motor, motorTarget, motorLimit, frequency "
                                 "and damping of a Joint");
            }
            return validateJoint(joint);
        });
    }
    if (id == kComponentId<Animator>) {
        return check<Animator>(bytes, [&](const Animator& animator) {
            return validated(animator, registry.get<Animator>(entity));
        });
    }
    if (id == kComponentId<IkTarget>) {
        return check<IkTarget>(
            bytes, [&](const IkTarget& target) { return validateIkTarget(registry, target); });
    }
    if (id == kComponentId<FootIk>) {
        return check<FootIk>(bytes, [](const FootIk& feet) { return validateFootIk(feet); });
    }
    if (id == kComponentId<VirtualCamera>) {
        return check<VirtualCamera>(
            bytes, [](const VirtualCamera& camera) { return validateVirtualCamera(camera); });
    }
    if (id == kComponentId<CameraRig>) {
        return check<CameraRig>(
            bytes, [&](const CameraRig& rig) { return validateCameraRig(registry, entity, rig); });
    }
    if (id == kComponentId<Sequence>) {
        return check<Sequence>(bytes, [&](const Sequence& sequence) {
            return sequence.asset == registry.get<Sequence>(entity)->asset
                       ? validateSequence(sequence)
                       : makeError(ErrorCode::InvalidArgument,
                                   "scripts cannot change the asset of a Sequence");
        });
    }
    if (id == kComponentId<NavBlocker>) {
        return check<NavBlocker>(bytes, [](const NavBlocker& b) { return validateNavBlocker(b); });
    }
    if (id == kComponentId<NavAgent>) {
        return check<NavAgent>(bytes, [](const NavAgent& a) { return validateNavAgent(a); });
    }
    if (id == kComponentId<AudioSource>) {
        return check<AudioSource>(bytes,
                                  [](const AudioSource& s) { return validateAudioSource(s); });
    }
    KAGAMI_ASSERT(id == kComponentId<ScriptState>, "validateWrite of a non-writable component");
    return check<ScriptState>(bytes, [](const ScriptState& s) { return validateScriptState(s); });
}

ScriptHost& hostOf(lua_State* state) {
    return *static_cast<ScriptHost*>(lua_callbacks(state)->userdata);
}

Entity entityArgument(lua_State* state, int index) {
    const double id = luaL_checknumber(state, index);
    if (id < 0.0 || id >= 0x1p53 || std::trunc(id) != id) { // NaN fails the last test.
        luaL_error(state, "entity ids are non-negative integers");
    }
    return entityFromPacked(static_cast<std::uint64_t>(id));
}

Vec3d vectorArgument(lua_State* state, int index, const char* name) {
    std::array<double, 3> v{};
    if (!lua_istable(state, index) || lua_objlen(state, index) != 3) {
        luaL_error(state, "%s must be {x, y, z}", name);
    }
    for (int i = 0; i < 3; ++i) {
        lua_rawgeti(state, index, i + 1);
        const double value = lua_isnumber(state, -1) != 0 ? lua_tonumber(state, -1) : NAN;
        lua_pop(state, 1);
        if (!(std::abs(value) <= 1e30)) { // Fits a float.
            luaL_error(state, "%s must hold three finite numbers", name);
        }
        v.at(static_cast<std::size_t>(i)) = value;
    }
    return {v[0], v[1], v[2]};
}

void readMembers(lua_State* state, int index, const char* what,
                 const std::function<void(std::string_view, int)>& read) {
    if (!lua_istable(state, index)) {
        luaL_error(state, "%s", what);
    }
    lua_pushnil(state);
    while (lua_next(state, index) != 0) {
        std::size_t length = 0;
        const char* text =
            lua_type(state, -2) == LUA_TSTRING ? lua_tolstring(state, -2, &length) : "";
        read(std::string_view(text, length), lua_absindex(state, -1));
        lua_pop(state, 1);
    }
}

std::string_view nameOf(const Script& script) noexcept {
    return textOf(script.name);
}

std::optional<Guid> scriptAsset(const Script& script) noexcept {
    return parseGuid(nameOf(script));
}

bool validScriptName(std::string_view name) noexcept {
    return !name.empty() && name.size() <= 63 && std::ranges::all_of(name, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '.' || c == '-';
    });
}

Result<std::string> ScriptHost::compile(std::string_view source) {
    // Disable fastcalls for builtins wrapped for instruction-budget charging so direct calls
    // cannot bypass the sandbox wrappers.
    static constexpr std::array<const char*, 2> kDisabledBuiltins{"table.create", nullptr};
    lua_CompileOptions options{};
    options.optimizationLevel = 1;
    options.debugLevel = 1;
    options.disabledBuiltins = kDisabledBuiltins.data();
    std::size_t size = 0;
    const std::unique_ptr<char, decltype(&std::free)> bytecode(
        luau_compile(source.data(), source.size(), &options, &size), &std::free);
    if (bytecode == nullptr) {
        return makeError(ErrorCode::OutOfMemory, "Luau compiler allocation failed");
    }
    std::string bytes(bytecode.get(), size);
    // A failed compilation yields a 0 version byte followed by the message.
    if (bytes.empty() || bytes.front() == '\0') {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("script does not compile: {}",
                                     bytes.empty() ? std::string_view{} : bytes.substr(1)));
    }
    return bytes;
}

int ScriptHost::loadChunk(std::string_view name, std::string_view bytecode) {
    const std::string chunk = std::format("={}", name);
    for (int attempt = 0; attempt < 2; ++attempt) {
        const int top = lua_gettop(state_);
        bool ok = false;
        int ref = LUA_REFNIL;
        try {
            if (luau_load(state_, chunk.c_str(), bytecode.data(), bytecode.size(), 0) == LUA_OK) {
                ref = lua_ref(state_, -1);
                ok = true;
            }
        } catch (const std::exception&) {
            ok = false;
        }
        lua_settop(state_, top);
        if (ok) {
            return ref;
        }
        if (attempt == 0 && !collected_) {
            lua_gc(state_, LUA_GCCOLLECT, 0);
            collected_ = true;
            continue;
        }
        KAGAMI_ASSERT(false, "validated Luau bytecode failed to load");
    }
    return LUA_REFNIL;
}

void ScriptHost::load(std::span<const ScriptSource> scripts,
                      std::span<const std::string> compiled) {
    KAGAMI_ASSERT(compiled.empty() || compiled.size() == scripts.size(), "script count mismatch");
    for (const LoadedScript& loaded : scripts_) {
        lua_unref(state_, loaded.chunkRef);
    }
    scripts_.clear();
    lua_gc(state_, LUA_GCCOLLECT, 0);
    collected_ = true;
    for (const ScriptSource& script : scripts) {
        if (!compiled.empty()) {
            scripts_.push_back(LoadedScript{.name = script.name,
                                            .chunkRef = loadChunk(script.name, compiled.front())});
            compiled = compiled.subspan(1);
        } else {
            auto bytes = compile(script.source);
            KAGAMI_ASSERT(bytes.has_value(), "loaded scripts were validated by SetScript");
            scripts_.push_back(
                LoadedScript{.name = script.name, .chunkRef = loadChunk(script.name, *bytes)});
        }
    }
}

void ScriptHost::set(std::string_view name, std::string_view bytecode) {
    const auto found = std::ranges::lower_bound(scripts_, name, {}, &LoadedScript::name);
    const bool exists = found != scripts_.end() && found->name == name;
    if (bytecode.empty()) {
        KAGAMI_ASSERT(exists, "unloading a script that is not loaded");
        lua_unref(state_, found->chunkRef);
        scripts_.erase(found);
    } else if (exists) {
        lua_unref(state_, found->chunkRef);
        found->chunkRef = loadChunk(name, bytecode);
    } else {
        scripts_.insert(
            found, LoadedScript{.name = std::string(name), .chunkRef = loadChunk(name, bytecode)});
    }
}

Result<void> ScriptHost::loadAssets(std::vector<ScriptSource>& scripts, SimulationLibrary* library,
                                    const Registry& registry) {
    if (library == nullptr) {
        return {};
    }
    for (const Entity entity : registry.entities()) {
        const auto* script = registry.get<Script>(entity);
        const std::optional<Guid> asset = script != nullptr ? scriptAsset(*script) : std::nullopt;
        if (!asset) {
            continue;
        }
        const std::string_view name = nameOf(*script);
        const auto found = std::ranges::lower_bound(scripts, name, {}, &ScriptSource::name);
        if (found != scripts.end() && found->name == name) {
            continue;
        }
        const auto source = library->script(*asset);
        if (!source) {
            return std::unexpected(source.error());
        }
        auto bytecode = compile(**source);
        KAGAMI_ASSERT(bytecode.has_value(), "the library holds scripts that compile");
        scripts.insert(found, ScriptSource{.name = std::string(name), .source = **source});
        set(name, *bytecode);
    }
    return {};
}

void ScriptHost::run(const ScriptWorld& world, std::vector<ScriptError>& errors) {
    world_ = &world;
    const auto due = std::ranges::upper_bound(*world.messages, world.tick, {}, &Message::tick);
    std::vector<Message> messages(std::make_move_iterator(world.messages->begin()),
                                  std::make_move_iterator(due));
    world.messages->erase(world.messages->begin(), due);
    const auto recipient = [](const Message& message) { return message.to.packed(); };
    std::ranges::stable_sort(messages, {}, recipient);

    contacts_.clear();
    for (const physics::ContactEvent& event : world.physics->world.contacts()) {
        contacts_.emplace_back(event.a, &event);
        contacts_.emplace_back(event.b, &event);
    }
    std::ranges::stable_sort(contacts_, {}, &decltype(contacts_)::value_type::first);
    clipEvents_.clear();
    std::vector<std::string_view> names;
    for (const Entity entity : world.registry->entities()) {
        if (world.registry->get<Script>(entity) != nullptr) {
            names.clear();
            passedEvents(*world.registry, world.physics->library, entity, names);
            for (const std::string_view name : names) {
                clipEvents_.emplace_back(entity.packed(), name);
            }
        }
    }
    std::ranges::stable_sort(clipEvents_, {}, &decltype(clipEvents_)::value_type::first);

    // Handlers may spawn and remove entities: those of this tick are the ones it began with.
    std::vector<Entity> scripted;
    std::ranges::copy_if(
        world.registry->entities(), std::back_inserter(scripted),
        [&](Entity entity) { return world.registry->get<Script>(entity) != nullptr; });
    for (const Entity entity : scripted) {
        const Script* script = world.registry->get<Script>(entity);
        if (script == nullptr) {
            continue; // Removed by an earlier handler.
        }
        beginHandler(entity);
        const auto events = std::ranges::equal_range(messages, entity.packed(), {}, recipient);
        // A copy: a handler may remove its own entity.
        const std::string name(nameOf(*script));
        if (auto error = call(name, [&](lua_State* thread) {
                return callTick(thread, entity, std::span(events));
            })) {
            pushError(errors, {.tick = world.tick, .entity = entity, .message = std::move(*error)});
            continue;
        }
        commitHandler();
    }
    world_ = nullptr;
}

void ScriptHost::beginHandler(Entity entity) {
    writes_.clear();
    writeBytes_.clear();
    impulses_.clear();
    bodyActions_.clear();
    sounds_.clear();
    mix_.reset();
    music_.reset();
    spawns_.clear();
    removals_.clear();
    messages_.clear();
    sends_ = 0;
    level_.reset();
    steps_ = 0;
    self_ = entity;
    std::uint64_t seed = world_->tick ^ (entity.packed() * 0x9E3779B97F4A7C15ULL);
    random_ = Pcg32(splitMix64(seed), entity.packed());
}

void ScriptHost::commitHandler() {
    const ScriptWorld& world = *world_;
    for (const Write& write : writes_) {
        if (write.teleport) {
            Transform placed;
            std::memcpy(&placed, std::span(writeBytes_).subspan(write.offset).data(),
                        sizeof(placed));
            teleportEntity(*world.registry, *world.physics, write.entity, placed);
            continue;
        }
        std::memcpy(world.registry->component(write.entity, write.component),
                    std::span(writeBytes_).subspan(write.offset).data(),
                    kComponents[write.component].info->size);
        if (write.component == kComponentId<Joint>) {
            syncJoint(*world.physics, *world.registry, write.entity);
        }
    }
    for (const Impulse& push : impulses_) {
        world.physics->world.addImpulse(bodyOf(*world.physics, push.entity), push.impulse,
                                        push.point);
    }
    for (const auto& action : bodyActions_) {
        if (const auto* turn = std::get_if<BodyRotation>(&action)) {
            world.physics->world.rotateBody(bodyOf(*world.physics, turn->entity), turn->delta);
        } else {
            if (const auto* push = std::get_if<AngularImpulse>(&action)) {
                world.physics->world.addAngularImpulse(bodyOf(*world.physics, push->entity),
                                                       push->impulse);
                continue;
            }
            const auto& form = std::get<BodyForm>(action);
            *world.registry->get<RigidBody>(form.entity) = form.body;
            *world.registry->get<Model>(form.entity) = form.model;
            replaceBody(*world.physics, form.entity, form.body);
            syncJointsOf(*world.physics, *world.registry, form.entity);
        }
    }
    for (const Spawn& spawn : spawns_) {
        const auto loaded = loadAssets(*world.scripts, world.physics->library, *spawn.prefab);
        KAGAMI_ASSERT(loaded.has_value(), "the library loaded the prefab with its scripts");
        const Entity first =
            spawnPrefab(*world.registry, *world.physics, *spawn.prefab, spawn.command);
        KAGAMI_ASSERT(first == spawn.first, "kagami.spawn returned another id");
    }
    for (std::variant<Message, Cancel>& entry : messages_) {
        if (auto* message = std::get_if<Message>(&entry); message != nullptr) {
            queueMessage(*world.messages, std::move(*message));
            continue;
        }
        const Cancel& cancel = std::get<Cancel>(entry);
        std::erase_if(*world.messages, [&cancel](const Message& m) {
            return m.to == cancel.to && m.name == cancel.name;
        });
    }
    for (const Entity entity : removals_) {
        if (world.registry->alive(entity)) { // Else removed twice.
            removeEntity(*world.registry, *world.physics, *world.messages, entity);
        }
    }
    if (level_) {
        *world.level = std::move(level_);
    }
    for (const SoundStart& sound : sounds_) {
        pushSound(*world.sounds, sound);
    }
    if (mix_) {
        world.registry->resource<AudioMix>() = *mix_;
    }
    if (music_) {
        const bool valid =
            changeMusic(world.registry->resource<Music>(), *music_, world.tick).has_value();
        KAGAMI_ASSERT(valid, "kagami.music checked the state");
    }
}

bool ScriptHost::callTick(lua_State* thread, Entity entity,
                          std::span<const Message> messages) const {
    const auto self = static_cast<double>(entity.packed());
    lua_rawgetfield(thread, LUA_GLOBALSINDEX, "event");
    const int event = lua_gettop(thread);
    const bool events = lua_isfunction(thread, event);
    lua_rawgetfield(thread, LUA_GLOBALSINDEX, "tick");
    const bool ticks = lua_isfunction(thread, -1);
    if (!ticks && (!events || !lua_isnil(thread, -1))) {
        lua_pushstring(thread, "defines no tick(self) or event(self, event) function");
        return false;
    }
    if (!events && !messages.empty()) {
        lua_pushfstring(thread, "got the message '%s' but defines no event(self, event) function",
                        messages.front().name.c_str());
        return false;
    }
    if (events) {
        for (const auto& [id, contact] : std::ranges::equal_range(
                 contacts_, entity.packed(), {}, &decltype(contacts_)::value_type::first)) {
            lua_pushvalue(thread, event);
            lua_pushnumber(thread, self);
            pushContact(thread, *contact, id);
            lua_pushstring(thread, "contact");
            lua_setfield(thread, -2, "kind");
            if (lua_pcall(thread, 2, 0, 0) != LUA_OK) {
                return false;
            }
        }
        for (const auto& [id, name] : std::ranges::equal_range(
                 clipEvents_, entity.packed(), {}, &decltype(clipEvents_)::value_type::first)) {
            lua_pushvalue(thread, event);
            lua_pushnumber(thread, self);
            lua_createtable(thread, 0, 2);
            lua_pushstring(thread, "animation");
            lua_setfield(thread, -2, "kind");
            lua_pushlstring(thread, name.data(), name.size());
            lua_setfield(thread, -2, "name");
            if (lua_pcall(thread, 2, 0, 0) != LUA_OK) {
                return false;
            }
        }
        for (const Message& message : messages) {
            lua_pushvalue(thread, event);
            lua_pushnumber(thread, self);
            lua_createtable(thread, 0, 4);
            lua_pushstring(thread, "message");
            lua_setfield(thread, -2, "kind");
            lua_pushlstring(thread, message.name.data(), message.name.size());
            lua_setfield(thread, -2, "name");
            lua_pushnumber(thread, message.value);
            lua_setfield(thread, -2, "value");
            if (message.from.isValid()) {
                lua_pushnumber(thread, static_cast<double>(message.from.packed()));
                lua_setfield(thread, -2, "from");
            }
            if (lua_pcall(thread, 2, 0, 0) != LUA_OK) {
                return false;
            }
        }
    }
    if (!ticks) {
        return true;
    }
    lua_pushnumber(thread, self); // `tick` is on top.
    return lua_pcall(thread, 1, 0, 0) == LUA_OK;
}

std::optional<std::string> ScriptHost::runAttempt(std::string_view script, int chunkRef,
                                                  const std::function<bool(lua_State*)>& body) {
    const int top = lua_gettop(state_);
    std::optional<std::string> error;
    try {
        lua_State* thread = lua_newthread(state_);
        luaL_sandboxthread(thread); // Fresh globals: nothing persists to the next call.
        lua_getref(thread, chunkRef);
        lua_clonefunction(thread, -1); // Reuses the loaded prototype with thread's fresh globals.
        lua_remove(thread, -2);
        if (lua_pcall(thread, 0, 0, 0) != LUA_OK || !body(thread)) {
            const char* message = lua_tostring(thread, -1);
            error = std::format("{}: {}", script, message != nullptr ? message : "error");
        }
    } catch (const std::exception& exception) {
        // Luau raises errors as C++ exceptions. One raised outside lua_pcall (an allocation in
        // lua_newthread or lua_clonefunction past the memory budget) stops at this boundary.
        error = std::format("{}: {}", script, exception.what());
    }
    lua_settop(state_, top);
    return error;
}

std::optional<std::string> ScriptHost::call(std::string_view script,
                                            const std::function<bool(lua_State*)>& body) {
    const auto found = std::ranges::lower_bound(scripts_, script, {}, &LoadedScript::name);
    if (found == scripts_.end() || found->name != script) {
        return std::format("no script named '{}' is loaded", script);
    }
    const bool cleanBefore = collected_;
    oomHit_ = false;
    std::optional<std::string> error = runAttempt(script, found->chunkRef, body);
    collected_ = false;
    // If an allocation hit kMemoryBudget while uncollected garbage from earlier handlers sat in
    // the heap, collect and retry from a clean state so OOM is independent of prior handlers.
    if (oomHit_ && !cleanBefore) {
        lua_gc(state_, LUA_GCCOLLECT, 0);
        collected_ = true;
        oomHit_ = false;
        beginHandler(self_);
        error = runAttempt(script, found->chunkRef, body);
        collected_ = false;
    }
    if (oomHit_ || memory_ >= kCollectThreshold) {
        lua_gc(state_, LUA_GCCOLLECT, 0);
        collected_ = true;
    }
    return error;
}

bool ScriptHost::scripted(Entity entity) const {
    if (world_->registry->get<Script>(entity) != nullptr) {
        return true;
    }
    return std::ranges::any_of(spawns_, [entity](const Spawn& spawn) {
        return spawn.first == entity &&
               spawn.prefab->get<Script>(*spawn.prefab->entities().begin()) != nullptr;
    });
}

const std::byte* ScriptHost::current(Entity entity, std::uint32_t component) const {
    for (const Write& write : std::views::reverse(writes_)) {
        if (write.entity == entity && write.component == component) {
            return std::span(writeBytes_).subspan(write.offset).data();
        }
    }
    if (!world_->registry->alive(entity)) {
        return nullptr;
    }
    return static_cast<const std::byte*>(
        std::as_const(*world_->registry).component(entity, component));
}

int ScriptHost::luaGet(lua_State* state) {
    const ScriptHost& host = hostOf(state);
    const Entity entity = entityArgument(state, 1);
    const std::uint32_t id = componentArgument(state, 2);
    charge(state, 1 + host.writes_.size()); // current() scans the pending writes.
    const std::byte* bytes = host.current(entity, id);
    if (bytes == nullptr) {
        lua_pushnil(state);
        return 1;
    }
    pushStruct(state, *kComponents[id].info, std::span(bytes, kComponents[id].info->size));
    return 1;
}

int ScriptHost::luaSet(lua_State* state) {
    ScriptHost& host = hostOf(state);
    const Entity entity = entityArgument(state, 1);
    const std::uint32_t id = componentArgument(state, 2);
    const reflect::TypeInfo& type = *kComponents[id].info;
    if (!writable(id)) {
        luaL_error(state, "scripts cannot write %s", std::string(type.name).c_str());
    }
    charge(state, 1 + host.writes_.size()); // current() scans the pending writes.
    const std::byte* base = host.current(entity, id);
    if (base == nullptr) {
        luaL_error(state, "entity has no %s", std::string(type.name).c_str());
    }
    static_assert(std::ranges::all_of(kComponents, [](const reflect::TypeOps& ops) {
        return ops.info->size <= kMaxComponentBytes;
    }));
    std::array<std::byte, kMaxComponentBytes> bytes{};
    std::memcpy(bytes.data(), base, type.size);
    if (auto error = readStruct(state, 3, type, std::span(bytes).first(type.size))) {
        luaL_error(state, "%s", error->c_str());
    }
    if (auto valid = validateWrite(*host.world_->registry, entity, id, bytes.data()); !valid) {
        luaL_error(state, "%s", valid.error().message.c_str());
    }
    if (id == kComponentId<Light> && host.sunElsewhere(state, entity, bytes.data())) {
        luaL_error(state, "a world holds at most one Sun light");
    }
    const std::size_t offset = host.writeBytes_.size();
    std::ranges::copy(std::span(bytes).first(type.size), std::back_inserter(host.writeBytes_));
    host.writes_.push_back(Write{.entity = entity, .component = id, .offset = offset});
    return 0;
}

bool ScriptHost::sunElsewhere(lua_State* state, Entity entity, const std::byte* bytes) const {
    const auto isSun = [](const std::byte* light) {
        Light value;
        std::memcpy(&value, light, sizeof(Light));
        return value.kind == LightKind::Sun;
    };
    if (!isSun(bytes)) {
        return false;
    }
    // Earlier writes and spawns of this handler commit together with this one, so they count.
    charge(state, std::uint64_t{world_->registry->slotCount()} * (1 + writes_.size()));
    return std::ranges::any_of(world_->registry->entities(),
                               [&](Entity other) {
                                   const std::byte* light =
                                       other == entity ? nullptr
                                                       : current(other, kComponentId<Light>);
                                   return light != nullptr && isSun(light);
                               }) ||
           std::ranges::any_of(spawns_,
                               [](const Spawn& spawn) { return loadOf(*spawn.prefab).suns > 0; });
}

int ScriptHost::luaRandom(lua_State* state) {
    lua_pushnumber(state, hostOf(state).random_.nextDouble01());
    return 1;
}

int ScriptHost::luaTick(lua_State* state) {
    lua_pushnumber(state, static_cast<double>(hostOf(state).world_->tick));
    return 1;
}

Result<void> checkScript(std::string_view source) {
    if (source.size() > kMaxScriptBytes) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("scripts hold at most {} bytes", kMaxScriptBytes));
    }
    return ScriptHost::compile(source).transform([](const std::string&) {});
}

Result<CommandResult> World::setScript(const SetScript& command) {
    if (!validScriptName(command.name)) {
        return makeError(ErrorCode::InvalidArgument,
                         "script names are 1-63 bytes of [A-Za-z0-9_.-]");
    }
    if (command.source.size() > kMaxScriptBytes) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("scripts hold at most {} bytes", kMaxScriptBytes));
    }
    const auto found = std::ranges::lower_bound(scripts_, command.name, {}, &ScriptSource::name);
    const bool exists = found != scripts_.end() && found->name == command.name;
    if (command.source.empty()) {
        if (!exists) {
            return makeError(ErrorCode::NotFound,
                             std::format("no script named '{}' is loaded", command.name));
        }
        scripts_.erase(found);
        host_->set(command.name, {});
        return CommandResult{};
    }
    auto compiled = ScriptHost::compile(command.source);
    if (!compiled) {
        return std::unexpected(compiled.error());
    }
    if (exists) {
        found->source = command.source;
    } else {
        scripts_.insert(found, ScriptSource{.name = command.name, .source = command.source});
    }
    host_->set(command.name, *compiled); // The bytecode validated above.
    return CommandResult{};
}

} // namespace kagami::runtime

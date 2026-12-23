// SPDX-License-Identifier: Apache-2.0
#include "script_host.hpp"

#include "physics_sync.hpp"
#include "script_values.hpp"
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

/// Byte comparisons the plain-search wrappers charge as one safepoint.
constexpr std::uint64_t kComparesPerStep = 1024;

/// Worst-case comparisons of a naive search for a `needle`-byte string in `haystack` bytes, in
/// safepoints. Luau's plain search (string.find, string.split) runs without interrupts.
[[nodiscard]] std::uint64_t searchSteps(std::size_t haystack, std::size_t needle) {
    if (needle == 0 || needle > haystack) {
        return 0;
    }
    return static_cast<std::uint64_t>(haystack - needle + 1) * needle / kComparesPerStep;
}

/// A reference value without __tostring, whose default text is its heap address. Addresses
/// differ between processes, so scripts see only the type name (replay determinism).
[[nodiscard]] bool addressText(lua_State* state, int index) {
    switch (lua_type(state, index)) {
    case LUA_TTABLE:
    case LUA_TFUNCTION:
    case LUA_TUSERDATA:
    case LUA_TLIGHTUSERDATA:
    case LUA_TTHREAD:
    case LUA_TBUFFER:
        break;
    default:
        return false;
    }
    if (luaL_getmetafield(state, index, "__tostring") == 0) {
        return true;
    }
    lua_pop(state, 1);
    return false;
}

/// Calls upvalue 1 with this call's arguments and returns all of its results.
int forward(lua_State* state) {
    const int arguments = lua_gettop(state);
    lua_pushvalue(state, lua_upvalueindex(1));
    lua_insert(state, 1);
    lua_call(state, arguments, LUA_MULTRET);
    return lua_gettop(state);
}

/// Replaces `table[name]` (the globals when `table` is null) with `wrapper`, which receives the
/// original as upvalue 1.
void wrap(lua_State* state, const char* table, const char* name, lua_CFunction wrapper) {
    if (table != nullptr) {
        lua_getglobal(state, table);
        lua_getfield(state, -1, name);
        lua_pushcclosure(state, wrapper, name, 1);
        lua_setfield(state, -2, name);
        lua_pop(state, 1);
        return;
    }
    lua_getglobal(state, name);
    lua_pushcclosure(state, wrapper, name, 1);
    lua_setglobal(state, name);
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
           id == kComponentId<AudioSource>;
}

Result<void> validateWrite(const Registry& registry, Entity entity, std::uint32_t id,
                           std::byte* bytes) {
    if (id == kComponentId<Transform>) {
        const auto* body = registry.get<RigidBody>(entity);
        if ((body != nullptr && body->motion != MotionType::Kinematic) ||
            registry.get<Character>(entity) != nullptr) {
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
    if (id == kComponentId<AudioSource>) {
        return check<AudioSource>(bytes,
                                  [](const AudioSource& s) { return validateAudioSource(s); });
    }
    KAGAMI_ASSERT(id == kComponentId<ScriptState>, "validateWrite of a non-writable component");
    return check<ScriptState>(bytes, [](const ScriptState& s) -> Result<void> {
        if (!std::ranges::all_of(s.values, [](double v) { return std::isfinite(v); })) {
            return makeError(ErrorCode::InvalidArgument, "ScriptState values must be finite");
        }
        return {};
    });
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

bool validScriptName(std::string_view name) noexcept {
    return !name.empty() && name.size() <= 63 && std::ranges::all_of(name, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '.' || c == '-';
    });
}

ScriptHost::ScriptHost() : state_(lua_newstate(&ScriptHost::allocate, this)) {
    KAGAMI_ASSERT(state_ != nullptr, "Luau state allocation failed");
    lua_Callbacks* callbacks = lua_callbacks(state_);
    callbacks->userdata = this;
    callbacks->interrupt = &ScriptHost::interrupt;

    // No os, io, debug or coroutine library; base functions that expose the GC, the
    // environment or output are removed, and math.random is replaced by kagami.random.
    constexpr std::array<std::pair<const char*, lua_CFunction>, 8> kLibraries{{
        {"", luaopen_base},
        {LUA_TABLIBNAME, luaopen_table},
        {LUA_STRLIBNAME, luaopen_string},
        {LUA_MATHLIBNAME, luaopen_math},
        {LUA_BITLIBNAME, luaopen_bit32},
        {LUA_UTF8LIBNAME, luaopen_utf8},
        {LUA_BUFFERLIBNAME, luaopen_buffer},
        {LUA_VECLIBNAME, luaopen_vector},
    }};
    for (const auto& [name, open] : kLibraries) {
        lua_pushcfunction(state_, open, nullptr);
        lua_pushstring(state_, name);
        lua_call(state_, 1, 0);
    }
    for (const char* name : {"gcinfo", "collectgarbage", "getfenv", "setfenv", "print"}) {
        lua_pushnil(state_);
        lua_setglobal(state_, name);
    }
    lua_getglobal(state_, LUA_MATHLIBNAME);
    lua_pushnil(state_);
    lua_setfield(state_, -2, "random");
    lua_pushnil(state_);
    lua_setfield(state_, -2, "randomseed");
    lua_pop(state_, 1);
    wrap(state_, nullptr, "tostring", &ScriptHost::luaToString);
    wrap(state_, LUA_STRLIBNAME, "format", &ScriptHost::luaFormat);
    wrap(state_, LUA_STRLIBNAME, "find", &ScriptHost::luaFind);
    wrap(state_, LUA_STRLIBNAME, "split", &ScriptHost::luaSplit);

    constexpr std::array<std::pair<const char*, lua_CFunction>, 11> kFunctions{{
        {"get", &ScriptHost::luaGet},
        {"set", &ScriptHost::luaSet},
        {"random", &ScriptHost::luaRandom},
        {"tick", &ScriptHost::luaTick},
        {"raycast", &ScriptHost::luaRaycast},
        {"sweep", &ScriptHost::luaSweep},
        {"overlap", &ScriptHost::luaOverlap},
        {"contacts", &ScriptHost::luaContacts},
        {"character", &ScriptHost::luaCharacter},
        {"impulse", &ScriptHost::luaImpulse},
        {"play_sound", &ScriptHost::luaPlaySound},
    }};
    lua_createtable(state_, 0, static_cast<int>(kFunctions.size()) + 1);
    for (const auto& [name, function] : kFunctions) {
        lua_pushcfunction(state_, function, name);
        lua_setfield(state_, -2, name);
    }
    lua_pushnumber(state_, 1.0 / World::kTicksPerSecond);
    lua_setfield(state_, -2, "dt");
    lua_setglobal(state_, "kagami");
    luaL_sandbox(state_); // Libraries and globals become read-only.
}

ScriptHost::~ScriptHost() {
    lua_close(state_);
}

void ScriptHostDeleter::operator()(ScriptHost* host) const noexcept {
    delete host; // NOLINT(cppcoreguidelines-owning-memory): unique_ptr deleter of World::host_.
}

Result<std::string> ScriptHost::compile(std::string_view source) {
    lua_CompileOptions options{};
    options.optimizationLevel = 1;
    options.debugLevel = 1;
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

void ScriptHost::load(std::span<const ScriptSource> scripts) {
    bytecode_.clear();
    for (const ScriptSource& script : scripts) {
        auto bytes = compile(script.source);
        KAGAMI_ASSERT(bytes.has_value(), "loaded scripts were validated by SetScript");
        bytecode_.emplace_back(script.name, std::move(*bytes));
    }
}

void ScriptHost::set(std::string_view name, std::string bytecode) {
    const auto found =
        std::ranges::lower_bound(bytecode_, name, {}, &std::pair<std::string, std::string>::first);
    const bool exists = found != bytecode_.end() && found->first == name;
    if (bytecode.empty()) {
        KAGAMI_ASSERT(exists, "unloading a script that is not loaded");
        bytecode_.erase(found);
    } else if (exists) {
        found->second = std::move(bytecode);
    } else {
        bytecode_.emplace(found, std::string(name), std::move(bytecode));
    }
}

void ScriptHost::run(Registry& registry, EntityPhysics& physics, std::uint64_t tick,
                     std::vector<ScriptError>& errors, std::vector<SoundEvent>& sounds) {
    registry_ = &registry;
    physics_ = &physics;
    tick_ = tick;
    // Handlers write existing components only; nothing creates entities, so the view stays valid.
    for (const Entity entity : registry.entities()) {
        const Script* script = registry.get<Script>(entity);
        if (script == nullptr) {
            continue;
        }
        const std::string_view name(script->name.data(),
                                    strnlen(script->name.data(), script->name.size()));
        beginHandler(entity);
        if (auto error = call(entity, name, "tick")) {
            if (errors.size() == World::kMaxScriptErrors) {
                errors.erase(errors.begin());
            }
            errors.push_back(ScriptError{.tick = tick, .entity = entity, .message = *error});
            continue;
        }
        commitHandler(registry, physics, sounds);
    }
    registry_ = nullptr;
    physics_ = nullptr;
}

void ScriptHost::beginHandler(Entity entity) {
    writes_.clear();
    writeBytes_.clear();
    impulses_.clear();
    sounds_.clear();
    steps_ = 0;
    std::uint64_t seed = tick_ ^ (entity.packed() * 0x9E3779B97F4A7C15ULL);
    random_ = Pcg32(splitMix64(seed), entity.packed());
}

void ScriptHost::commitHandler(Registry& registry, EntityPhysics& physics,
                               std::vector<SoundEvent>& sounds) const {
    for (const Write& write : writes_) {
        std::memcpy(registry.component(write.entity, write.component),
                    std::span(writeBytes_).subspan(write.offset).data(),
                    kComponents[write.component].info->size);
        if (write.component == kComponentId<Joint>) {
            syncJoint(physics, registry, write.entity);
        }
    }
    for (const Impulse& push : impulses_) {
        physics.world.addImpulse(bodyOf(physics, push.entity), push.impulse, push.point);
    }
    for (const SoundStart& sound : sounds_) {
        if (sounds.size() == World::kMaxSoundEvents) {
            sounds.erase(sounds.begin());
        }
        sounds.emplace_back(sound);
    }
}

std::optional<std::string> ScriptHost::call(Entity entity, std::string_view script,
                                            const char* handler) {
    const auto found = std::ranges::lower_bound(bytecode_, script, {},
                                                &std::pair<std::string, std::string>::first);
    if (found == bytecode_.end() || found->first != script) {
        return std::format("no script named '{}' is loaded", script);
    }
    const int top = lua_gettop(state_);
    std::optional<std::string> error;
    try {
        lua_State* thread = lua_newthread(state_);
        luaL_sandboxthread(thread); // Fresh globals: nothing persists to the next call.
        const std::string chunk = std::format("={}", script);
        const auto failed = [&](int status) {
            if (status == LUA_OK) {
                return false;
            }
            const char* message = lua_tostring(thread, -1);
            error = std::format("{}: {}", script, message != nullptr ? message : "error");
            return true;
        };
        if (!failed(
                luau_load(thread, chunk.c_str(), found->second.data(), found->second.size(), 0)) &&
            !failed(lua_pcall(thread, 0, 0, 0))) {
            lua_rawgetfield(thread, LUA_GLOBALSINDEX, handler);
            if (lua_isfunction(thread, -1)) {
                lua_pushnumber(thread, static_cast<double>(entity.packed()));
                static_cast<void>(failed(lua_pcall(thread, 1, 0, 0)));
            } else {
                error = std::format("{}: defines no {}(self) function", script, handler);
            }
        }
    } catch (const std::exception& exception) {
        // Luau raises errors as C++ exceptions. One raised outside lua_pcall (an allocation in
        // lua_newthread or luau_load past the memory budget) stops at this adapter boundary.
        error = std::format("{}: {}", script, exception.what());
    }
    lua_settop(state_, top);
    // Collect after every handler, so one script's garbage never counts against the next.
    lua_gc(state_, LUA_GCCOLLECT, 0);
    return error;
}

const std::byte* ScriptHost::current(Entity entity, std::uint32_t component) const {
    for (const Write& write : std::views::reverse(writes_)) {
        if (write.entity == entity && write.component == component) {
            return std::span(writeBytes_).subspan(write.offset).data();
        }
    }
    if (!registry_->alive(entity)) {
        return nullptr;
    }
    return static_cast<const std::byte*>(std::as_const(*registry_).component(entity, component));
}

// The Luau allocator contract (lua_Alloc) is realloc/free on raw blocks.
// NOLINTBEGIN(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
void* ScriptHost::allocate(void* host, void* block, std::size_t oldSize, std::size_t newSize) {
    std::size_t& memory = static_cast<ScriptHost*>(host)->memory_;
    const std::size_t old = block != nullptr ? oldSize : 0;
    if (newSize == 0) {
        std::free(block);
        memory -= old;
        return nullptr;
    }
    if (newSize > old && memory - old + newSize > kMemoryBudget) {
        return nullptr; // Luau raises LUA_ERRMEM in the running handler.
    }
    void* resized = std::realloc(block, newSize);
    if (resized != nullptr) {
        memory = memory - old + newSize;
    }
    return resized;
}
// NOLINTEND(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)

void ScriptHost::interrupt(lua_State* state, int gc) {
    if (gc >= 0) {
        return; // GC steps are not script instructions.
    }
    charge(state, 1);
}

void ScriptHost::charge(lua_State* state, std::uint64_t steps) {
    ScriptHost& host = hostOf(state);
    host.steps_ += steps;
    if (host.steps_ > kInstructionBudget) {
        luaL_error(state, "instruction budget of %llu safepoints exceeded",
                   static_cast<unsigned long long>(kInstructionBudget));
    }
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
    if (auto valid = validateWrite(*host.registry_, entity, id, bytes.data()); !valid) {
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
    // Earlier writes of this handler commit together with this one, so they count.
    charge(state, std::uint64_t{registry_->slotCount()} * (1 + writes_.size()));
    return std::ranges::any_of(registry_->entities(), [&](Entity other) {
        const std::byte* light = other == entity ? nullptr : current(other, kComponentId<Light>);
        return light != nullptr && isSun(light);
    });
}

int ScriptHost::luaRandom(lua_State* state) {
    lua_pushnumber(state, hostOf(state).random_.nextDouble01());
    return 1;
}

int ScriptHost::luaTick(lua_State* state) {
    lua_pushnumber(state, static_cast<double>(hostOf(state).tick_));
    return 1;
}

int ScriptHost::luaToString(lua_State* state) {
    luaL_checkany(state, 1);
    if (addressText(state, 1)) {
        lua_pushstring(state, luaL_typename(state, 1));
        return 1;
    }
    return forward(state);
}

int ScriptHost::luaFormat(lua_State* state) {
    for (int index = 2; index <= lua_gettop(state); ++index) {
        if (addressText(state, index)) {
            lua_pushstring(state, luaL_typename(state, index));
            lua_replace(state, index);
        }
    }
    return forward(state);
}

int ScriptHost::luaFind(lua_State* state) {
    std::size_t haystack = 0;
    std::size_t needle = 0;
    luaL_checklstring(state, 1, &haystack);
    const char* pattern = luaL_checklstring(state, 2, &needle);
    // Patterns run in the interrupt-checked matcher; plain text goes to an unchecked search.
    const bool plain =
        lua_toboolean(state, 4) != 0 ||
        std::string_view(pattern, needle).find_first_of("^$*+?.([%-") == std::string_view::npos;
    if (plain) {
        charge(state, searchSteps(haystack, needle));
    }
    return forward(state);
}

int ScriptHost::luaSplit(lua_State* state) {
    std::size_t haystack = 0;
    std::size_t needle = 1; // The default separator is ",".
    luaL_checklstring(state, 1, &haystack);
    if (!lua_isnoneornil(state, 2)) {
        luaL_checklstring(state, 2, &needle);
    }
    charge(state, searchSteps(haystack, needle));
    return forward(state);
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
    host_->set(command.name, std::move(*compiled)); // The bytecode validated above.
    return CommandResult{};
}

} // namespace kagami::runtime

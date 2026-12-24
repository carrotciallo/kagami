// SPDX-License-Identifier: Apache-2.0
// The Luau state of the script host: its libraries, budgets, and the library functions that are
// wrapped to keep scripts deterministic and within budget (docs/data_model.md §7).
#include "script_host.hpp"

#include <kagami/core/assert.hpp>

#include <Luau/Common.h>
#include <lua.h>
#include <lualib.h>

#include <array>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <utility>

namespace kagami::runtime {
namespace {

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

void enableLuauFixes() noexcept {
    static std::once_flag once;
    std::call_once(once, [] {
        // Luau 0.748 leaves LuauGcHeapShrinkFix off by default; without it, lgc.cpp subtracts
        // unsigned heap sizes when the heap shrinks across a cycle and overflows int64_t.
        for (Luau::FValue<bool>* flag = Luau::FValue<bool>::list; flag != nullptr;
             flag = flag->next) {
            if (std::string_view(flag->name) == "LuauGcHeapShrinkFix") {
                flag->value = true;
                break;
            }
        }
    });
}

} // namespace

ScriptHost::ScriptHost() : state_((enableLuauFixes(), lua_newstate(&ScriptHost::allocate, this))) {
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

    constexpr std::array<std::pair<const char*, lua_CFunction>, 26> kFunctions{{
        {"get", &ScriptHost::luaGet},
        {"set", &ScriptHost::luaSet},
        {"random", &ScriptHost::luaRandom},
        {"tick", &ScriptHost::luaTick},
        {"held", &ScriptHost::luaHeld},
        {"pressed", &ScriptHost::luaPressed},
        {"released", &ScriptHost::luaReleased},
        {"axis", &ScriptHost::luaAxis},
        {"raycast", &ScriptHost::luaRaycast},
        {"sweep", &ScriptHost::luaSweep},
        {"overlap", &ScriptHost::luaOverlap},
        {"contacts", &ScriptHost::luaContacts},
        {"character", &ScriptHost::luaCharacter},
        {"impulse", &ScriptHost::luaImpulse},
        {"find_path", &ScriptHost::luaFindPath},
        {"play_sound", &ScriptHost::luaPlaySound},
        {"mix", &ScriptHost::luaMix},
        {"music", &ScriptHost::luaMusic},
        {"find", &ScriptHost::luaFindEntity},
        {"spawn", &ScriptHost::luaSpawn},
        {"remove", &ScriptHost::luaRemove},
        {"teleport", &ScriptHost::luaTeleport},
        {"send", &ScriptHost::luaSend},
        {"cancel", &ScriptHost::luaCancel},
        {"load_level", &ScriptHost::luaLoadLevel},
        {"animate", &ScriptHost::luaAnimate},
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

// The Luau allocator contract (lua_Alloc) is realloc/free on raw blocks.
// NOLINTBEGIN(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
void* ScriptHost::allocate(void* host, void* block, std::size_t oldSize, std::size_t newSize) {
    auto* self = static_cast<ScriptHost*>(host);
    std::size_t& memory = self->memory_;
    const std::size_t old = block != nullptr ? oldSize : 0;
    if (newSize == 0) {
        std::free(block);
        memory -= old;
        return nullptr;
    }
    if (newSize > old && memory - old + newSize > kMemoryBudget) {
        self->oomHit_ = true;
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

} // namespace kagami::runtime

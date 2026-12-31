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
#include <limits>
#include <mutex>
#include <string_view>
#include <utility>

namespace kagami::runtime {
namespace {

/// Byte comparisons the plain-search wrappers charge as one safepoint.
constexpr std::uint64_t kComparesPerStep = 1024;
/// Bytes copied, filled or transformed by a native string/buffer call per safepoint.
constexpr std::uint64_t kBytesPerStep = 256;
/// Table elements scanned, moved or initialized by a native table call per safepoint.
constexpr std::uint64_t kElementsPerStep = 8;

enum class CostKind : std::uint8_t {
    BufferCreate,
    BufferToString,
    BufferFill,
    BufferCopy,
    TableFind,
    TableConcat,
    TableMove,
    TableClone,
    TableCreate,
    StringRep,
    StringArg1,
};

struct ChargedBuiltin {
    const char* library;
    const char* name;
    CostKind kind;
};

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

/// Replaces `table[name]` with `wrapper`, passing the original as upvalue 1 and `kind` as upvalue
/// 2.
void wrapCharged(lua_State* state, const ChargedBuiltin& builtin, lua_CFunction wrapper) {
    lua_getglobal(state, builtin.library);
    lua_getfield(state, -1, builtin.name);
    lua_pushinteger(state, static_cast<int>(builtin.kind));
    lua_pushcclosure(state, wrapper, builtin.name, 2);
    lua_setfield(state, -2, builtin.name);
    lua_pop(state, 1);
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
    constexpr std::array<ChargedBuiltin, 14> kCharged{{
        {LUA_BUFFERLIBNAME, "create", CostKind::BufferCreate},
        {LUA_BUFFERLIBNAME, "tostring", CostKind::BufferToString},
        {LUA_BUFFERLIBNAME, "fromstring", CostKind::StringArg1},
        {LUA_BUFFERLIBNAME, "fill", CostKind::BufferFill},
        {LUA_BUFFERLIBNAME, "copy", CostKind::BufferCopy},
        {LUA_TABLIBNAME, "find", CostKind::TableFind},
        {LUA_TABLIBNAME, "concat", CostKind::TableConcat},
        {LUA_TABLIBNAME, "move", CostKind::TableMove},
        {LUA_TABLIBNAME, "clone", CostKind::TableClone},
        {LUA_TABLIBNAME, "create", CostKind::TableCreate},
        {LUA_STRLIBNAME, "rep", CostKind::StringRep},
        {LUA_STRLIBNAME, "reverse", CostKind::StringArg1},
        {LUA_STRLIBNAME, "upper", CostKind::StringArg1},
        {LUA_STRLIBNAME, "lower", CostKind::StringArg1},
    }};
    for (const ChargedBuiltin& builtin : kCharged) {
        wrapCharged(state_, builtin, &ScriptHost::luaCharged);
    }

    constexpr std::array<std::pair<const char*, lua_CFunction>, 30> kFunctions{{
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
        {"angular_impulse", &ScriptHost::luaAngularImpulse},
        {"body_velocity", &ScriptHost::luaBodyVelocity},
        {"turn_body", &ScriptHost::luaTurnBody},
        {"copy_body_form", &ScriptHost::luaCopyBodyForm},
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
        if (newSize > old) {
            self->allocatedBytes_ += newSize - old;
        }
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
    const int results = forward(state);
    if (results > 0 && lua_type(state, -1) == LUA_TSTRING) {
        charge(state, static_cast<std::uint64_t>(lua_objlen(state, -1)) / kBytesPerStep);
    }
    return results;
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

namespace {

/// Saturating `a * b` for unsigned counts.
[[nodiscard]] std::uint64_t satMul(std::uint64_t a, std::uint64_t b) noexcept {
    if (a == 0 || b == 0) {
        return 0;
    }
    return a > std::numeric_limits<std::uint64_t>::max() / b
               ? std::numeric_limits<std::uint64_t>::max()
               : a * b;
}

[[nodiscard]] std::uint64_t bufferFillSteps(lua_State* state) {
    std::size_t length = 0;
    if (lua_tobuffer(state, 1, &length) == nullptr || lua_isnumber(state, 2) == 0) {
        return 0;
    }
    const std::int64_t offset = lua_tointeger(state, 2);
    if (offset < 0 || !std::cmp_less_equal(offset, length)) {
        return 0;
    }
    const std::size_t remaining = length - static_cast<std::size_t>(offset);
    const std::int64_t count =
        lua_isnoneornil(state, 4) ? static_cast<std::int64_t>(remaining) : lua_tointeger(state, 4);
    if (count <= 0 || !std::cmp_less_equal(count, remaining)) {
        return 0;
    }
    return static_cast<std::uint64_t>(count) / kBytesPerStep;
}

[[nodiscard]] std::uint64_t bufferCopySteps(lua_State* state) {
    std::size_t targetLength = 0;
    std::size_t sourceLength = 0;
    if (lua_tobuffer(state, 1, &targetLength) == nullptr || lua_isnumber(state, 2) == 0 ||
        lua_tobuffer(state, 3, &sourceLength) == nullptr) {
        return 0;
    }
    const std::int64_t targetOffset = lua_tointeger(state, 2);
    const std::int64_t sourceOffset = lua_isnoneornil(state, 4) ? 0 : lua_tointeger(state, 4);
    if (targetOffset < 0 || sourceOffset < 0 || !std::cmp_less_equal(targetOffset, targetLength) ||
        !std::cmp_less_equal(sourceOffset, sourceLength)) {
        return 0;
    }
    const std::size_t sourceRemaining = sourceLength - static_cast<std::size_t>(sourceOffset);
    const std::size_t targetRemaining = targetLength - static_cast<std::size_t>(targetOffset);
    const std::int64_t count = lua_isnoneornil(state, 5)
                                   ? static_cast<std::int64_t>(sourceRemaining)
                                   : lua_tointeger(state, 5);
    if (count <= 0 || !std::cmp_less_equal(count, sourceRemaining) ||
        !std::cmp_less_equal(count, targetRemaining)) {
        return 0;
    }
    return static_cast<std::uint64_t>(count) / kBytesPerStep;
}

[[nodiscard]] std::uint64_t tableFindSteps(lua_State* state) {
    if (!lua_istable(state, 1)) {
        return 0;
    }
    const auto length = static_cast<std::int64_t>(lua_objlen(state, 1));
    const std::int64_t init = lua_isnoneornil(state, 3) ? 1 : lua_tointeger(state, 3);
    if (init < 1 || length < init) {
        return 0;
    }
    return static_cast<std::uint64_t>(length - init + 1) / kElementsPerStep;
}

[[nodiscard]] std::uint64_t tableConcatSteps(lua_State* state) {
    if (!lua_istable(state, 1)) {
        return 0;
    }
    std::size_t separatorLength = 0;
    if (!lua_isnoneornil(state, 2) && lua_isstring(state, 2) != 0) {
        lua_tolstring(state, 2, &separatorLength);
    }
    const std::int64_t first = lua_isnoneornil(state, 3) ? 1 : lua_tointeger(state, 3);
    const std::int64_t last = lua_isnoneornil(state, 4)
                                  ? static_cast<std::int64_t>(lua_objlen(state, 1))
                                  : lua_tointeger(state, 4);
    if (last < first) {
        return 0;
    }
    const std::uint64_t count = static_cast<std::uint64_t>(last - first) + 1U;
    return (count / kElementsPerStep) + (satMul(count - 1U, separatorLength) / kBytesPerStep);
}

[[nodiscard]] std::uint64_t tableMoveSteps(lua_State* state) {
    if (!lua_istable(state, 1) || lua_isnumber(state, 2) == 0 || lua_isnumber(state, 3) == 0) {
        return 0;
    }
    const std::int64_t first = lua_tointeger(state, 2);
    const std::int64_t last = lua_tointeger(state, 3);
    if (last < first) {
        return 0;
    }
    return (static_cast<std::uint64_t>(last - first) + 1U) / kElementsPerStep;
}

[[nodiscard]] std::uint64_t tableCreateSteps(lua_State* state) {
    if (lua_isnumber(state, 1) == 0) {
        return 0;
    }
    const std::int64_t count = lua_tointeger(state, 1);
    return count > 0 ? static_cast<std::uint64_t>(count) / kElementsPerStep : 0;
}

[[nodiscard]] std::uint64_t stringRepSteps(lua_State* state) {
    if (lua_isstring(state, 1) == 0 || lua_isnumber(state, 2) == 0) {
        return 0;
    }
    std::size_t length = 0;
    lua_tolstring(state, 1, &length);
    const std::int64_t count = lua_tointeger(state, 2);
    if (count <= 0) {
        return 0;
    }
    return satMul(static_cast<std::uint64_t>(count), length) / kBytesPerStep;
}

[[nodiscard]] std::uint64_t stringArg1Steps(lua_State* state) {
    if (lua_isstring(state, 1) == 0) {
        return 0;
    }
    std::size_t length = 0;
    lua_tolstring(state, 1, &length);
    return length / kBytesPerStep;
}

[[nodiscard]] std::uint64_t bufferCreateSteps(lua_State* state) {
    if (lua_isnumber(state, 1) == 0) {
        return 0;
    }
    const std::int64_t size = lua_tointeger(state, 1);
    return size > 0 ? static_cast<std::uint64_t>(size) / kBytesPerStep : 0;
}

[[nodiscard]] std::uint64_t bufferToStringSteps(lua_State* state) {
    std::size_t length = 0;
    return lua_tobuffer(state, 1, &length) != nullptr ? length / kBytesPerStep : 0;
}

[[nodiscard]] std::uint64_t preCallSteps(lua_State* state, CostKind kind) {
    switch (kind) {
    case CostKind::BufferCreate:
        return bufferCreateSteps(state);
    case CostKind::BufferToString:
        return bufferToStringSteps(state);
    case CostKind::BufferFill:
        return bufferFillSteps(state);
    case CostKind::BufferCopy:
        return bufferCopySteps(state);
    case CostKind::TableFind:
        return tableFindSteps(state);
    case CostKind::TableConcat:
        return tableConcatSteps(state);
    case CostKind::TableMove:
        return tableMoveSteps(state);
    case CostKind::TableClone:
        return lua_istable(state, 1)
                   ? static_cast<std::uint64_t>(lua_objlen(state, 1)) / kElementsPerStep
                   : 0;
    case CostKind::TableCreate:
        return tableCreateSteps(state);
    case CostKind::StringRep:
        return stringRepSteps(state);
    case CostKind::StringArg1:
        return stringArg1Steps(state);
    }
    KAGAMI_ASSERT(false, "unhandled charged Luau builtin");
    return 0;
}

} // namespace

int ScriptHost::luaCharged(lua_State* state) {
    const auto kind = static_cast<CostKind>(lua_tointeger(state, lua_upvalueindex(2)));
    charge(state, preCallSteps(state, kind));
    const ScriptHost& host = hostOf(state);
    const std::uint64_t allocatedBefore = host.allocatedBytes_;
    const int results = forward(state);
    if (kind == CostKind::TableClone) {
        charge(state, (host.allocatedBytes_ - allocatedBefore) / kBytesPerStep);
    } else if (kind == CostKind::TableConcat && results > 0 && lua_type(state, -1) == LUA_TSTRING) {
        charge(state, static_cast<std::uint64_t>(lua_objlen(state, -1)) / kBytesPerStep);
    }
    return results;
}

} // namespace kagami::runtime

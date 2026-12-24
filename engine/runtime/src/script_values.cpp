// SPDX-License-Identifier: Apache-2.0
#include "script_values.hpp"

#include <kagami/runtime/world.hpp>

#include <lua.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <span>
#include <string_view>

namespace kagami::runtime {
namespace {

using reflect::FieldInfo;
using reflect::FieldKind;

/// Number of scalar components of a numeric field kind; 0 for the other kinds.
[[nodiscard]] int components(FieldKind kind) noexcept {
    switch (kind) {
    case FieldKind::Float:
    case FieldKind::Double:
    case FieldKind::Int32:
    case FieldKind::UInt32:
    case FieldKind::UInt64:
    case FieldKind::Entity:
        return 1;
    case FieldKind::Float2:
        return 2;
    case FieldKind::Float3:
    case FieldKind::Double3:
        return 3;
    case FieldKind::Float4:
    case FieldKind::Quat:
        return 4;
    case FieldKind::UInt2:
    case FieldKind::UInt3:
    case FieldKind::UInt4:
    case FieldKind::Float3x3:
    case FieldKind::Float3x4:
    case FieldKind::Float4x4:
    case FieldKind::Address:
    case FieldKind::Guid:
    case FieldKind::String64:
    case FieldKind::Enum:
    case FieldKind::Struct:
    case FieldKind::Padding:
        return 0;
    }
    return 0;
}

[[nodiscard]] bool visible(FieldKind kind) noexcept {
    return components(kind) != 0 || kind == FieldKind::String64 || kind == FieldKind::Enum ||
           kind == FieldKind::Struct;
}

/// The storage of each numeric field kind's scalars.
enum class Scalar : std::uint8_t { F32, F64, I32, U32, U64 };

[[nodiscard]] Scalar scalarOf(FieldKind kind) noexcept {
    if (kind == FieldKind::Double || kind == FieldKind::Double3) {
        return Scalar::F64;
    }
    if (kind == FieldKind::Int32) {
        return Scalar::I32;
    }
    if (kind == FieldKind::UInt32) {
        return Scalar::U32;
    }
    if (kind == FieldKind::UInt64 || kind == FieldKind::Entity) {
        return Scalar::U64;
    }
    return Scalar::F32; // Float, Float2-4 and Quat: components() excluded the rest.
}

/// Scalar `i` of a numeric field element at `p`.
[[nodiscard]] double scalar(FieldKind kind, std::span<const std::byte> p, int i) noexcept {
    const auto load = [p, i]<typename T>(T /*tag*/) {
        T value{};
        std::memcpy(&value, p.subspan(static_cast<std::size_t>(i) * sizeof(T)).data(), sizeof(T));
        return static_cast<double>(value);
    };
    switch (scalarOf(kind)) {
    case Scalar::F32:
        return load(float{});
    case Scalar::F64:
        return load(double{});
    case Scalar::I32:
        return load(std::int32_t{});
    case Scalar::U32:
        return load(std::uint32_t{});
    case Scalar::U64:
        return load(std::uint64_t{});
    }
    return 0.0;
}

/// Stores scalar `i` of a numeric field element; returns false when out of the kind's range.
[[nodiscard]] bool store(FieldKind kind, std::span<std::byte> p, int i, double value) noexcept {
    const auto put = [p, i]<typename T>(T stored) {
        std::memcpy(p.subspan(static_cast<std::size_t>(i) * sizeof(T)).data(), &stored, sizeof(T));
        return true;
    };
    const bool integral = std::trunc(value) == value;
    switch (scalarOf(kind)) {
    case Scalar::F32:
        return std::isfinite(value) && std::abs(value) <= 3.4e38 && put(static_cast<float>(value));
    case Scalar::F64:
        return std::isfinite(value) && put(value);
    case Scalar::I32:
        return integral && value >= INT32_MIN && value <= INT32_MAX &&
               put(static_cast<std::int32_t>(value));
    case Scalar::U32:
        return integral && value >= 0.0 && value <= UINT32_MAX &&
               put(static_cast<std::uint32_t>(value));
    case Scalar::U64:
        return integral && value >= 0.0 && value < 0x1p53 && put(static_cast<std::uint64_t>(value));
    }
    return false;
}

void pushElement(lua_State* state, const FieldInfo& field, std::span<const std::byte> p);

// NOLINTNEXTLINE(misc-no-recursion): nested schema structs; depth is bounded by the schema.
void pushFields(lua_State* state, const reflect::TypeInfo& type, std::span<const std::byte> bytes) {
    lua_createtable(state, 0, static_cast<int>(type.fields.size()));
    for (const FieldInfo& field : type.fields) {
        if (!visible(field.kind)) {
            continue;
        }
        const std::span<const std::byte> p = bytes.subspan(field.offset);
        if (field.count == 0) {
            pushElement(state, field, p);
        } else {
            lua_createtable(state, static_cast<int>(field.count), 0);
            for (std::uint32_t i = 0; i < field.count; ++i) {
                pushElement(state, field, p.subspan(std::size_t{i} * reflect::elementSize(field)));
                lua_rawseti(state, -2, static_cast<int>(i) + 1);
            }
        }
        lua_setfield(state, -2, std::string(field.name).c_str());
    }
}

// NOLINTNEXTLINE(misc-no-recursion): nested schema structs; depth is bounded by the schema.
void pushElement(lua_State* state, const FieldInfo& field, std::span<const std::byte> p) {
    if (field.kind == FieldKind::Struct) {
        pushFields(state, *field.type, p);
        return;
    }
    if (field.kind == FieldKind::String64) {
        std::array<char, 64> text{};
        std::memcpy(text.data(), p.data(), text.size());
        lua_pushlstring(state, text.data(), textOf(text).size());
        return;
    }
    if (field.kind == FieldKind::Enum) {
        std::uint32_t value = 0;
        std::memcpy(&value, p.data(), sizeof(value));
        for (const reflect::EnumValue& entry : field.enumInfo->values) {
            if (entry.value == value) {
                lua_pushlstring(state, entry.name.data(), entry.name.size());
                return;
            }
        }
        lua_pushnil(state);
        return;
    }
    const int n = components(field.kind);
    if (n == 1) {
        lua_pushnumber(state, scalar(field.kind, p, 0));
        return;
    }
    lua_createtable(state, n, 0);
    for (int i = 0; i < n; ++i) {
        lua_pushnumber(state, scalar(field.kind, p, i));
        lua_rawseti(state, -2, i + 1);
    }
}

std::optional<std::string> readString(lua_State* state, int index, std::span<std::byte> p) {
    std::size_t length = 0;
    const char* text =
        lua_type(state, index) == LUA_TSTRING ? lua_tolstring(state, index, &length) : nullptr;
    if (text == nullptr || length > 63) {
        return "expected a string of at most 63 bytes";
    }
    if (std::string_view{text, length}.contains('\0')) {
        return "expected a string without NUL";
    }
    std::memset(p.data(), 0, 64);
    std::memcpy(p.data(), text, length);
    return std::nullopt;
}

std::optional<std::string> readEnum(lua_State* state, int index, const reflect::EnumInfo& info,
                                    std::span<std::byte> p) {
    // Compare with the Lua length: Lua strings may hold NUL, and a C-string comparison would
    // accept "Spot\0x" as "Spot".
    std::size_t length = 0;
    const char* text =
        lua_type(state, index) == LUA_TSTRING ? lua_tolstring(state, index, &length) : nullptr;
    for (const reflect::EnumValue& entry : info.values) {
        if (text != nullptr && entry.name == std::string_view{text, length}) {
            std::memcpy(p.data(), &entry.value, sizeof(entry.value));
            return std::nullopt;
        }
    }
    return std::format("expected a {} name", info.name);
}

std::optional<std::string> readElement(lua_State* state, int index, const FieldInfo& field,
                                       std::span<std::byte> p);

// NOLINTNEXTLINE(misc-no-recursion): nested schema structs; depth is bounded by the schema.
std::optional<std::string> readFields(lua_State* state, int index, const reflect::TypeInfo& type,
                                      std::span<std::byte> bytes) {
    if (!lua_istable(state, index)) {
        return std::format("{} must be a table", type.name);
    }
    lua_pushnil(state);
    while (lua_next(state, index) != 0) {
        // Key at -2, value at -1.
        if (lua_type(state, -2) != LUA_TSTRING) {
            lua_pop(state, 2);
            return std::format("{} keys must be field names", type.name);
        }
        std::size_t keyLength = 0;
        const char* keyText = lua_tolstring(state, -2, &keyLength);
        const std::string_view key{keyText, keyLength};
        const FieldInfo* field = nullptr;
        for (const FieldInfo& candidate : type.fields) {
            if (candidate.name == key && visible(candidate.kind)) {
                field = &candidate;
            }
        }
        if (field == nullptr) {
            std::string message = std::format("{} has no field '{}'", type.name, key);
            lua_pop(state, 2);
            return message;
        }
        const int value = lua_absindex(state, -1);
        std::optional<std::string> error;
        if (field->count == 0) {
            error = readElement(state, value, *field, bytes.subspan(field->offset));
        } else if (!lua_istable(state, value) ||
                   lua_objlen(state, value) != static_cast<int>(field->count)) {
            error = std::format("{}.{} must be an array of {}", type.name, key, field->count);
        } else {
            for (std::uint32_t i = 0; i < field->count && !error; ++i) {
                lua_rawgeti(state, value, static_cast<int>(i) + 1);
                error = readElement(
                    state, lua_absindex(state, -1), *field,
                    bytes.subspan(field->offset + (std::size_t{i} * reflect::elementSize(*field))));
                lua_pop(state, 1);
            }
        }
        if (error) {
            lua_pop(state, 2);
            return std::format("{}.{}: {}", type.name, key, *error);
        }
        lua_pop(state, 1);
    }
    return std::nullopt;
}

// NOLINTNEXTLINE(misc-no-recursion): nested schema structs; depth is bounded by the schema.
std::optional<std::string> readElement(lua_State* state, int index, const FieldInfo& field,
                                       std::span<std::byte> p) {
    if (field.kind == FieldKind::Struct) {
        return readFields(state, index, *field.type, p);
    }
    if (field.kind == FieldKind::String64) {
        return readString(state, index, p);
    }
    if (field.kind == FieldKind::Enum) {
        return readEnum(state, index, *field.enumInfo, p);
    }
    const int n = components(field.kind);
    if (n == 1) {
        if (lua_type(state, index) != LUA_TNUMBER ||
            !store(field.kind, p, 0, lua_tonumber(state, index))) {
            return "expected a number in range";
        }
        return std::nullopt;
    }
    if (!lua_istable(state, index) || lua_objlen(state, index) != n) {
        return std::format("expected an array of {} numbers", n);
    }
    for (int i = 0; i < n; ++i) {
        lua_rawgeti(state, index, i + 1);
        const bool stored =
            lua_type(state, -1) == LUA_TNUMBER && store(field.kind, p, i, lua_tonumber(state, -1));
        lua_pop(state, 1);
        if (!stored) {
            return std::format("expected an array of {} numbers in range", n);
        }
    }
    return std::nullopt;
}

} // namespace

void pushStruct(lua_State* state, const reflect::TypeInfo& type, std::span<const std::byte> bytes) {
    pushFields(state, type, bytes);
}

std::optional<std::string> readStruct(lua_State* state, int index, const reflect::TypeInfo& type,
                                      std::span<std::byte> bytes) {
    return readFields(state, lua_absindex(state, index), type, bytes);
}

} // namespace kagami::runtime

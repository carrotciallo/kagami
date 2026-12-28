// SPDX-License-Identifier: Apache-2.0
#pragma once

// Reflection tables emitted by tools/schemac for every schema struct (docs/data_model.md §1).
// They describe the exact C++ layout, including explicit padding, and drive generic code: the
// scene JSON reader/writer and the shader_lib ABI test.

#include <cstdint>
#include <limits>
#include <span>
#include <string_view>

namespace kagami {
class BinaryReader;
class BinaryWriter;
} // namespace kagami

namespace kagami::reflect {

enum class FieldKind : std::uint8_t {
    Float,
    Double,
    Int32,
    UInt32,
    UInt64,
    Float2,
    Float3,
    Float4,
    Double3,
    Quat, ///< x, y, z, w floats.
    UInt2,
    UInt3,
    UInt4,
    Float3x3, ///< Row-major.
    Float3x4,
    Float4x4,
    Address, ///< GPU device address (uint64).
    Guid,
    Entity,   ///< Packed generational entity handle (uint64).
    String64, ///< NUL-padded UTF-8, at most 63 bytes.
    Enum,     ///< uint32 storage.
    Struct,
    Padding, ///< Explicit layout padding (uint32 words); never serialized.
};

struct TypeInfo;

struct EnumValue {
    std::string_view name;
    std::uint32_t value = 0;
};

struct EnumInfo {
    std::string_view name;
    std::span<const EnumValue> values;
};

/// What the number, text or GUID of a field stands for, where its kind does not say it.
enum class FieldUse : std::uint8_t {
    Value,
    Radians,
    Flag,        ///< 0 or 1.
    Bits,        ///< A set of the numbers from 0 to FieldHints::most.
    Color,       ///< Linear Rec.2020, each part from 0 to 1.
    ColorRec709, ///< The same in linear Rec.709.
    Radiance,    ///< Linear Rec.2020 without an upper limit.
    State        ///< Written by the simulation, and not by an author.
};

/// How to show a field to an author and what it can be set to. The rules of the module that uses
/// it still decide: they also look at the other fields.
struct FieldHints {
    FieldUse use = FieldUse::Value;
    double least = std::numeric_limits<double>::lowest(); ///< Of each number.
    double most = std::numeric_limits<double>::max();
    std::string_view unit;  ///< As people write it. That of Radians follows the angle: "/s".
    std::string_view asset; ///< Names of the asset types that it can name, with '|' between them.
    /// Has an effect only while the enum field with the index `whenField` has one of the values
    /// whose bits are in `whenValues`. 0: always.
    std::uint32_t whenField = 0;
    std::uint32_t whenValues = 0;
};

struct FieldInfo {
    std::string_view name;
    FieldKind kind = FieldKind::Float;
    std::uint32_t offset = 0;
    std::uint32_t size = 0;             ///< Whole field, all array elements.
    std::uint32_t count = 0;            ///< Array length; 0 for a single value.
    const TypeInfo* type = nullptr;     ///< FieldKind::Struct.
    const EnumInfo* enumInfo = nullptr; ///< FieldKind::Enum.
    FieldHints hints{};
};

struct TypeInfo {
    std::string_view name;
    std::uint32_t size = 0;
    std::uint32_t alignment = 0;
    std::span<const FieldInfo> fields;
};

/// Bytes of one array element of `field` (the whole field when it is not an array).
[[nodiscard]] constexpr std::uint32_t elementSize(const FieldInfo& field) noexcept {
    return field.count == 0 ? field.size : field.size / field.count;
}

/// Bytes the generated write() emits for `type`: its layout without explicit padding.
// NOLINTNEXTLINE(misc-no-recursion): nested schema structs; depth is bounded by the schema.
[[nodiscard]] constexpr std::uint32_t serializedSize(const TypeInfo& type) noexcept {
    std::uint32_t size = type.size;
    for (const FieldInfo& field : type.fields) {
        if (field.kind == FieldKind::Padding) {
            size -= field.size;
        } else if (field.kind == FieldKind::Struct) {
            const std::uint32_t count = field.count == 0 ? 1 : field.count;
            size -= field.size - (serializedSize(*field.type) * count);
        }
    }
    return size;
}

/// Type-erased operations on a serializable schema type (ECS components and resources).
struct TypeOps {
    const TypeInfo* info = nullptr;
    void (*construct)(void* target) = nullptr; ///< Default-constructs in place.
    void (*write)(BinaryWriter& out, const void* value) = nullptr;
    void (*read)(BinaryReader& in, void* value) = nullptr;
};

} // namespace kagami::reflect

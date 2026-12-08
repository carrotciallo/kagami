// SPDX-License-Identifier: Apache-2.0
#pragma once

// Reflection tables emitted by tools/schemac for every schema struct (docs/data_model.md §1).
// They describe the exact C++ layout, including explicit padding, and drive generic code: the
// scene JSON reader/writer and the shader_lib ABI test.

#include <cstdint>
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

struct FieldInfo {
    std::string_view name;
    FieldKind kind = FieldKind::Float;
    std::uint32_t offset = 0;
    std::uint32_t size = 0;             ///< Whole field, all array elements.
    std::uint32_t count = 0;            ///< Array length; 0 for a single value.
    const TypeInfo* type = nullptr;     ///< FieldKind::Struct.
    const EnumInfo* enumInfo = nullptr; ///< FieldKind::Enum.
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

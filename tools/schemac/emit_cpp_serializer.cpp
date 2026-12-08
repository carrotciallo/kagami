// SPDX-License-Identifier: Apache-2.0
// Binary serializer emission for serializable schema structs (docs/data_model.md §1): write()
// and read() field by field through BinaryWriter/BinaryReader, skipping explicit padding.

#include "model.hpp"

#include <format>
#include <string_view>

namespace kagami::schemac {
namespace {

using reflect::FieldKind;

/// Scalar component names of a vector-like field kind, empty for other kinds.
std::string_view components(FieldKind kind) {
    switch (kind) {
    case FieldKind::Float2:
        return "xy";
    case FieldKind::Float3:
    case FieldKind::Double3:
        return "xyz";
    case FieldKind::Float4:
    case FieldKind::Quat:
        return "xyzw";
    case FieldKind::Float:
    case FieldKind::Double:
    case FieldKind::Int32:
    case FieldKind::UInt32:
    case FieldKind::UInt64:
    case FieldKind::UInt2:
    case FieldKind::UInt3:
    case FieldKind::UInt4:
    case FieldKind::Float3x3:
    case FieldKind::Float3x4:
    case FieldKind::Float4x4:
    case FieldKind::Address:
    case FieldKind::Guid:
    case FieldKind::Entity:
    case FieldKind::String64:
    case FieldKind::Enum:
    case FieldKind::Struct:
    case FieldKind::Padding:
        break;
    }
    return {};
}

// One write statement for `value` (an lvalue expression) of the field's element kind.
std::string writeElement(const Field& field, const std::string& value) {
    switch (field.kind) {
    case FieldKind::Float:
        return std::format("out.f32({});", value);
    case FieldKind::Double:
        return std::format("out.f64({});", value);
    case FieldKind::Int32:
        return std::format("out.i32({});", value);
    case FieldKind::UInt32:
        return std::format("out.u32({});", value);
    case FieldKind::UInt64:
        return std::format("out.u64({});", value);
    case FieldKind::Float2:
    case FieldKind::Float3:
    case FieldKind::Float4:
    case FieldKind::Quat:
    case FieldKind::Double3: {
        const std::string_view op = field.kind == FieldKind::Double3 ? "f64" : "f32";
        std::string out;
        for (const char c : components(field.kind)) {
            out += std::format("{}out.{}({}.{});", out.empty() ? "" : " ", op, value, c);
        }
        return out;
    }
    case FieldKind::Guid:
        return std::format("out.u64({0}.high); out.u64({0}.low);", value);
    case FieldKind::Entity:
        return std::format("out.u64({}.packed());", value);
    case FieldKind::String64:
        return std::format("out.bytes(std::as_bytes(std::span({})));", value);
    case FieldKind::Enum:
        return std::format("out.u32(static_cast<std::uint32_t>({}));", value);
    case FieldKind::Struct:
        return std::format("write(out, {});", value);
    case FieldKind::UInt2:
    case FieldKind::UInt3:
    case FieldKind::UInt4:
    case FieldKind::Float3x3:
    case FieldKind::Float3x4:
    case FieldKind::Float4x4:
    case FieldKind::Address:
    case FieldKind::Padding:
        break; // GPU-only kinds are never serialized
    }
    return {};
}

std::string readElement(const Field& field, const std::string& value) {
    switch (field.kind) {
    case FieldKind::Float:
        return std::format("{} = in.f32();", value);
    case FieldKind::Double:
        return std::format("{} = in.f64();", value);
    case FieldKind::Int32:
        return std::format("{} = in.i32();", value);
    case FieldKind::UInt32:
        return std::format("{} = in.u32();", value);
    case FieldKind::UInt64:
        return std::format("{} = in.u64();", value);
    case FieldKind::Float2:
    case FieldKind::Float3:
    case FieldKind::Float4:
    case FieldKind::Quat:
    case FieldKind::Double3: {
        const std::string_view op = field.kind == FieldKind::Double3 ? "f64" : "f32";
        std::string out;
        for (const char c : components(field.kind)) {
            out += std::format("{}{}.{} = in.{}();", out.empty() ? "" : " ", value, c, op);
        }
        return out;
    }
    case FieldKind::Guid:
        return std::format("{0}.high = in.u64(); {0}.low = in.u64();", value);
    case FieldKind::Entity:
        return std::format("{} = entityFromPacked(in.u64());", value);
    case FieldKind::String64:
        return std::format("{{ const std::span<const std::byte> bytes = in.bytes(64); if "
                           "(bytes.size() == 64) {{ std::memcpy({0}.data(), bytes.data(), 64); "
                           "{0}[63] = '\\0'; }} }}",
                           value);
    case FieldKind::Enum:
        return std::format("{{ const std::uint32_t raw = in.u32(); if (raw >= {1}U) {{ in.fail(); "
                           "}} else {{ {0} = static_cast<{2}>(raw); }} }}",
                           value, field.enumType->values.size(), field.type);
    case FieldKind::Struct:
        return std::format("read(in, {});", value);
    case FieldKind::UInt2:
    case FieldKind::UInt3:
    case FieldKind::UInt4:
    case FieldKind::Float3x3:
    case FieldKind::Float3x4:
    case FieldKind::Float4x4:
    case FieldKind::Address:
    case FieldKind::Padding:
        break;
    }
    return {};
}

} // namespace

void emitSerializer(std::string& out, const Struct& type) {
    out += std::format("inline void write([[maybe_unused]] BinaryWriter& out, [[maybe_unused]] "
                       "const {}& value) {{\n",
                       type.name);
    for (const Field& field : type.fields) {
        if (field.kind == FieldKind::Padding) {
            continue;
        }
        const std::string member = "value." + field.name;
        if (field.count == 0) {
            out += "    " + writeElement(field, member) + "\n";
        } else {
            out += std::format("    for (const auto& element : {}) {{\n        {}\n    }}\n",
                               member, writeElement(field, "element"));
        }
    }
    out += "}\n\n";
    out += std::format(
        "inline void read([[maybe_unused]] BinaryReader& in, [[maybe_unused]] {}& value) {{\n",
        type.name);
    for (const Field& field : type.fields) {
        if (field.kind == FieldKind::Padding) {
            continue;
        }
        const std::string member = "value." + field.name;
        if (field.count == 0) {
            out += "    " + readElement(field, member) + "\n";
        } else {
            out += std::format("    for (auto& element : {}) {{\n        {}\n    }}\n", member,
                               readElement(field, "element"));
        }
    }
    out += "}\n\n";
}

} // namespace kagami::schemac

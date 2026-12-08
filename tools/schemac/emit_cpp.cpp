// SPDX-License-Identifier: Apache-2.0
// C++ header emission: structs with explicit padding, layout static_asserts, reflection tables,
// binary serializers and the ECS component/resource registry (docs/data_model.md §1).

#include "model.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <string_view>

namespace kagami::schemac {
namespace {

using reflect::FieldKind;

std::string_view kindName(FieldKind kind) {
    switch (kind) {
    case FieldKind::Float:
        return "Float";
    case FieldKind::Double:
        return "Double";
    case FieldKind::Int32:
        return "Int32";
    case FieldKind::UInt32:
        return "UInt32";
    case FieldKind::UInt64:
        return "UInt64";
    case FieldKind::Float2:
        return "Float2";
    case FieldKind::Float3:
        return "Float3";
    case FieldKind::Float4:
        return "Float4";
    case FieldKind::Double3:
        return "Double3";
    case FieldKind::Quat:
        return "Quat";
    case FieldKind::UInt2:
        return "UInt2";
    case FieldKind::UInt3:
        return "UInt3";
    case FieldKind::UInt4:
        return "UInt4";
    case FieldKind::Float3x3:
        return "Float3x3";
    case FieldKind::Float3x4:
        return "Float3x4";
    case FieldKind::Float4x4:
        return "Float4x4";
    case FieldKind::Address:
        return "Address";
    case FieldKind::Guid:
        return "Guid";
    case FieldKind::Entity:
        return "Entity";
    case FieldKind::String64:
        return "String64";
    case FieldKind::Enum:
        return "Enum";
    case FieldKind::Struct:
        return "Struct";
    case FieldKind::Padding:
        return "Padding";
    }
    return {};
}

std::string elementType(const Field& field, bool gpu) {
    switch (field.kind) {
    case FieldKind::Float:
        return "float";
    case FieldKind::Double:
        return "double";
    case FieldKind::Int32:
        return "std::int32_t";
    case FieldKind::UInt32:
    case FieldKind::Padding:
        return "std::uint32_t";
    case FieldKind::UInt64:
        return "std::uint64_t";
    case FieldKind::Float2:
        return gpu ? "Float2" : "Vec2";
    case FieldKind::Float3:
        return gpu ? "Float3" : "Vec3";
    case FieldKind::Float4:
        return gpu ? "Float4" : "Vec4";
    case FieldKind::Double3:
        return "Vec3d";
    case FieldKind::Quat:
        return "Quat";
    case FieldKind::UInt2:
        return "UInt2";
    case FieldKind::UInt3:
        return "UInt3";
    case FieldKind::UInt4:
        return "UInt4";
    case FieldKind::Float3x3:
        return "Float3x3";
    case FieldKind::Float3x4:
        return "Float3x4";
    case FieldKind::Float4x4:
        return "Float4x4";
    case FieldKind::Address:
        return "DeviceAddress";
    case FieldKind::Guid:
        return "Guid";
    case FieldKind::Entity:
        return "Entity";
    case FieldKind::String64:
        return "std::array<char, 64>";
    case FieldKind::Enum:
    case FieldKind::Struct:
        return field.type;
    }
    return {};
}

std::string fieldType(const Field& field, bool gpu) {
    std::string element = elementType(field, gpu);
    if (field.count == 0) {
        return element;
    }
    return std::format("std::array<{}, {}>", element,
                       field.countName.empty() ? std::to_string(field.count) : field.countName);
}

/// Splits on '\n' and prefixes each line.
std::string comment(std::string_view text, std::string_view prefix) {
    std::string out;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        const std::string_view line = text.substr(0, end);
        out += std::string(prefix) + (line.empty() ? "" : " ") + std::string(line) + "\n";
        text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
    }
    return out;
}

std::string capitalized(std::string_view name) {
    std::string out(name);
    if (!out.empty()) {
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    }
    return out;
}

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

void emitStruct(std::string& out, const Struct& type) {
    out += comment(type.doc, "///");
    out += std::format("struct {} {{\n", type.name);
    for (const Field& field : type.fields) {
        std::string line = std::format("    {} {}", fieldType(field, type.gpu), field.name);
        if (!type.gpu) {
            line += field.defaultCpp ? "{" + *field.defaultCpp + "}" : "{}";
        }
        line += ';';
        if (!field.doc.empty()) {
            line += " ///< " + field.doc;
        }
        out += line + "\n";
    }
    out += "};\n\n";

    out += type.gpu ? std::format("static_assert(kIsGpuPod<{}>);\n", type.name)
                    : std::format("static_assert(std::is_trivially_copyable_v<{0}> && "
                                  "std::is_standard_layout_v<{0}>);\n",
                                  type.name);
    out += std::format("static_assert(sizeof({0}) == {1} && alignof({0}) == {2});\n", type.name,
                       type.size, type.alignment);
    for (const Field& field : type.fields) {
        out += std::format("static_assert(offsetof({}, {}) == {});\n", type.name, field.name,
                           field.offset);
    }
    if (type.pushConstant) {
        out += std::format("static_assert(sizeof({}) <= kPushConstantSize);\n", type.name);
    }
    out += '\n';
}

void emitReflection(std::string& out, const Schema& schema) {
    out += "namespace reflection {\n\n";
    for (const Enum& entry : schema.enums) {
        out += std::format("inline constexpr std::array<reflect::EnumValue, {}> k{}Values{{{{\n",
                           entry.values.size(), entry.name);
        for (const EnumValue& value : entry.values) {
            out += std::format("    {{.name = \"{}\", .value = {}}},\n", value.name, value.value);
        }
        out += "}};\n";
        out +=
            std::format("inline constexpr reflect::EnumInfo k{0}Enum{{.name = \"{0}\", .values = "
                        "k{0}Values}};\n\n",
                        entry.name);
    }
    for (const Struct& type : schema.structs) {
        out += std::format("inline constexpr std::array<reflect::FieldInfo, {}> k{}Fields{{{{\n",
                           type.fields.size(), type.name);
        for (const Field& field : type.fields) {
            std::string entry = std::format(
                "    {{.name = \"{}\", .kind = reflect::FieldKind::{}, .offset = {}, .size = {}, "
                ".count = {}",
                field.name, kindName(field.kind), field.offset, field.size, field.count);
            if (field.structType != nullptr) {
                entry += std::format(", .type = &k{}Info", field.structType->name);
            }
            if (field.enumType != nullptr) {
                entry += std::format(", .enumInfo = &k{}Enum", field.enumType->name);
            }
            out += entry + "},\n";
        }
        out += "}};\n";
        out += std::format("inline constexpr reflect::TypeInfo k{0}Info{{.name = \"{0}\", .size = "
                           "{1}, .alignment = {2}, .fields = k{0}Fields}};\n\n",
                           type.name, type.size, type.alignment);
    }
    out += std::format("/// Every struct of {}, in declaration order.\n",
                       schema.source.generic_string());
    out += std::format("inline constexpr std::array<const reflect::TypeInfo*, {}> k{}Types{{{{\n",
                       schema.structs.size(), capitalized(schema.name));
    for (const Struct& type : schema.structs) {
        out += std::format("    &k{}Info,\n", type.name);
    }
    out += "}};\n\n} // namespace reflection\n\n";
}

/// ECS registry: type-erased ops per component/resource, ids in schema order.
void emitRegistry(std::string& out, const Schema& schema, bool components) {
    const std::string_view kind = components ? "Component" : "Resource";
    std::vector<const Struct*> types;
    for (const Struct& type : schema.structs) {
        if (components ? type.component : type.resource) {
            types.push_back(&type);
        }
    }
    if (types.empty()) {
        return;
    }
    out += std::format("inline constexpr std::array<reflect::TypeOps, {}> k{}s{{{{\n", types.size(),
                       kind);
    for (const Struct* type : types) {
        out += std::format("    {{.info = &reflection::k{0}Info,\n"
                           "     .construct = [](void* target) {{ new (target) {0}{{}}; }},\n"
                           "     .write = [](BinaryWriter& out, const void* value) {{ write(out, "
                           "*static_cast<const {0}*>(value)); }},\n"
                           "     .read = [](BinaryReader& in, void* value) {{ read(in, "
                           "*static_cast<{0}*>(value)); }}}},\n",
                           type->name);
    }
    out += "}};\n\n";
    for (std::size_t i = 0; i < types.size(); ++i) {
        out += std::format("template <>\ninline constexpr std::uint32_t k{}Id<{}> = {};\n", kind,
                           types[i]->name, i);
    }
    out += '\n';
}

std::string_view cppScalar(std::string_view schemaType) {
    if (schemaType == "float") {
        return "float";
    }
    return schemaType == "int32" ? "std::int32_t" : "std::uint32_t";
}

void emitPreamble(std::string& out, const Schema& schema) {
    const bool gpu = std::ranges::any_of(schema.structs, &Struct::gpu);
    const bool serializable = std::ranges::any_of(schema.structs, &Struct::serializable);
    out += "// SPDX-License-Identifier: Apache-2.0\n";
    out += std::format("// Generated by tools/schemac from {}. Do not edit.\n",
                       schema.source.generic_string());
    out += "// clang-format off\n#pragma once\n\n";
    for (const std::string& line : schema.doc) {
        out += comment(line, "//");
    }
    if (!schema.doc.empty()) {
        out += '\n';
    }
    std::vector<std::string> includes{"kagami/core/reflection.hpp"};
    if (gpu) {
        includes.emplace_back("kagami/shader_lib/types.hpp");
    }
    if (serializable) {
        includes.emplace_back("kagami/core/binary_io.hpp");
    }
    for (const std::string& name : schema.imports) {
        includes.push_back(std::format("kagami/{}/{}.hpp", schema.module, name));
    }
    includes.insert(includes.end(), schema.cppIncludes.begin(), schema.cppIncludes.end());
    std::ranges::sort(includes);
    for (const std::string& include : includes) {
        out += std::format("#include <{}>\n", include);
    }
    out += "\n#include <array>\n#include <cstddef>\n#include <cstdint>\n";
    if (serializable) {
        out += "#include <cstring>\n#include <new>\n#include <span>\n";
    }
    if (!gpu) {
        out += "#include <numbers>\n#include <type_traits>\n";
    }
}

void emitConstantsAndEnums(std::string& out, const Schema& schema) {
    if (schema.version != 0) {
        out += "/// Source scene schema version; scene files carry it as \"schema_version\".\n";
        out += std::format("inline constexpr std::uint32_t kSchemaVersion = {}U;\n\n",
                           schema.version);
    }
    for (const Constant& constant : schema.constants) {
        out += comment(constant.doc, "///");
        const std::string value = constant.isBit
                                      ? std::format("1U << {}U", constant.value)
                                      : constant.value + (constant.type == "uint32" ? "U" : "");
        out += std::format("inline constexpr {} {} = {};\n", cppScalar(constant.type),
                           constant.name, value);
    }
    if (!schema.constants.empty()) {
        out += '\n';
    }
    for (const Enum& entry : schema.enums) {
        out += comment(entry.doc, "///");
        out += "// NOLINTNEXTLINE(performance-enum-size): schema enums are 4-byte fields\n";
        out += std::format("enum class {} : std::uint32_t {{\n", entry.name);
        for (const EnumValue& value : entry.values) {
            out += std::format("    {} = {},{}\n", value.name, value.value,
                               value.doc.empty() ? "" : " ///< " + value.doc);
        }
        out += "};\n\n";
    }
}

} // namespace

std::string emitCpp(const Schema& schema) {
    std::string out;
    emitPreamble(out, schema);
    out += std::format("\nnamespace {} {{\n\n", schema.cppNamespace);
    emitConstantsAndEnums(out, schema);
    for (const Struct& type : schema.structs) {
        emitStruct(out, type);
        if (type.serializable()) {
            emitSerializer(out, type);
        }
    }
    emitReflection(out, schema);
    emitRegistry(out, schema, true);
    emitRegistry(out, schema, false);
    out += std::format("}} // namespace {}\n", schema.cppNamespace);
    return out;
}

} // namespace kagami::schemac

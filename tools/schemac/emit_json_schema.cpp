// SPDX-License-Identifier: Apache-2.0
// JSON Schema (draft 2020-12) of the source scene format for component schemas
// (Charter §19.2-19.3): validation for hand- and LLM-authored scenes. emitMcpSchemas() emits the
// same struct schemas self-contained (references inlined) for the MCP tool input schemas.

#include "model.hpp"

#include <yyjson.h>

#include <cstdlib>
#include <format>
#include <memory>
#include <string>

namespace kagami::schemac {
namespace {

using reflect::FieldKind;

constexpr const char* kGuidPattern =
    "^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$";

class Builder {
public:
    Builder() : doc_(yyjson_mut_doc_new(nullptr)) {}

    yyjson_mut_val* object() { return yyjson_mut_obj(doc_.get()); }
    yyjson_mut_val* array() { return yyjson_mut_arr(doc_.get()); }
    yyjson_mut_val* no() { return yyjson_mut_false(doc_.get()); }
    yyjson_mut_val* text(const std::string& value) {
        return yyjson_mut_strncpy(doc_.get(), value.data(), value.size());
    }
    void set(yyjson_mut_val* target, const char* key, yyjson_mut_val* member) {
        yyjson_mut_obj_add_val(doc_.get(), target, key, member);
    }
    void setString(yyjson_mut_val* object, const char* key, const std::string& value) {
        yyjson_mut_obj_add_strncpy(doc_.get(), object, key, value.data(), value.size());
    }
    void setUint(yyjson_mut_val* object, const char* key, std::uint64_t value) {
        yyjson_mut_obj_add_uint(doc_.get(), object, key, value);
    }
    yyjson_mut_val* type(const char* name) {
        yyjson_mut_val* out = object();
        yyjson_mut_obj_add_str(doc_.get(), out, "type", name);
        return out;
    }
    yyjson_mut_val* ref(const std::string& name) {
        yyjson_mut_val* out = object();
        setString(out, "$ref", "#/$defs/" + name);
        return out;
    }
    yyjson_mut_val* fixedArray(yyjson_mut_val* items, std::uint32_t length) {
        yyjson_mut_val* out = type("array");
        set(out, "items", items);
        setUint(out, "minItems", length);
        setUint(out, "maxItems", length);
        return out;
    }
    yyjson_mut_val* parse(const std::string& json) {
        yyjson_doc* parsed = yyjson_read(json.data(), json.size(), 0);
        yyjson_mut_val* copy = yyjson_val_mut_copy(doc_.get(), yyjson_doc_get_root(parsed));
        yyjson_doc_free(parsed);
        return copy;
    }
    /// Keys are copied: they may come from temporaries.
    void setKeyCopy(yyjson_mut_val* object, const std::string& key, yyjson_mut_val* value) {
        yyjson_mut_obj_add(object, yyjson_mut_strncpy(doc_.get(), key.data(), key.size()), value);
    }
    std::string write(yyjson_mut_val* root,
                      yyjson_write_flag flags = YYJSON_WRITE_PRETTY_TWO_SPACES) {
        yyjson_mut_doc_set_root(doc_.get(), root);
        std::size_t length = 0;
        char* text = yyjson_mut_write(doc_.get(), flags, &length);
        const std::string out(text, length);
        std::free(text); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory):
                         // yyjson allocates with malloc
        return out + "\n";
    }

private:
    struct Deleter {
        void operator()(yyjson_mut_doc* doc) const noexcept { yyjson_mut_doc_free(doc); }
    };
    std::unique_ptr<yyjson_mut_doc, Deleter> doc_;
};

/// Joins line-wrapped doc text into single-line prose for JSON Schema descriptions.
std::string prose(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out += c == '\n' ? ' ' : c;
    }
    return out;
}

yyjson_mut_val* structSchema(Builder& b, const Struct& type, bool inlined);

/// An enum's schema: its value names.
yyjson_mut_val* enumSchema(Builder& b, const Enum& entry) {
    yyjson_mut_val* names = b.array();
    for (const EnumValue& item : entry.values) {
        yyjson_mut_arr_append(names, b.text(item.name));
    }
    yyjson_mut_val* def = b.object();
    if (!entry.doc.empty()) {
        b.setString(def, "description", prose(entry.doc));
    }
    b.set(def, "enum", names);
    return def;
}

/// `inlined` expands enum and struct references in place instead of naming $defs entries.
// NOLINTNEXTLINE(misc-no-recursion): depth is the struct nesting depth; the model rejects cycles
yyjson_mut_val* elementSchema(Builder& b, const Field& field, bool inlined) {
    const auto numbers = [&b](std::uint32_t n) { return b.fixedArray(b.type("number"), n); };
    switch (field.kind) {
    case FieldKind::Float:
    case FieldKind::Double:
        return b.type("number");
    case FieldKind::Int32:
        return b.type("integer");
    case FieldKind::UInt32:
    case FieldKind::UInt64: {
        yyjson_mut_val* out = b.type("integer");
        b.setUint(out, "minimum", 0);
        return out;
    }
    case FieldKind::Entity: {
        if (inlined) { // A tool argument; scene files hold ids only.
            return b.parse(R"({"type":["integer","string"],"minimum":0,)"
                           R"("description":"Entity id or unique name; 0 is none"})");
        }
        yyjson_mut_val* out = b.type("integer");
        b.setUint(out, "minimum", 0);
        return out;
    }
    case FieldKind::Float2:
        return numbers(2);
    case FieldKind::Float3:
    case FieldKind::Double3:
        return numbers(3);
    case FieldKind::Float4:
    case FieldKind::Quat:
        return numbers(4);
    case FieldKind::Guid: {
        yyjson_mut_val* out = b.type("string");
        b.setString(out, "pattern", kGuidPattern);
        return out;
    }
    case FieldKind::String64: {
        yyjson_mut_val* out = b.type("string");
        b.setUint(out, "maxLength", 63);
        return out;
    }
    case FieldKind::Enum:
        return inlined ? enumSchema(b, *field.enumType) : b.ref(field.type);
    case FieldKind::Struct:
        return inlined ? structSchema(b, *field.structType, true) : b.ref(field.type);
    case FieldKind::UInt2:
    case FieldKind::UInt3:
    case FieldKind::UInt4:
    case FieldKind::Float3x3:
    case FieldKind::Float3x4:
    case FieldKind::Float4x4:
    case FieldKind::Address:
    case FieldKind::Padding:
        break; // GPU-only kinds never reach a component
    }
    return nullptr;
}

// NOLINTNEXTLINE(misc-no-recursion): depth is the struct nesting depth; the model rejects cycles
yyjson_mut_val* structSchema(Builder& b, const Struct& type, bool inlined) {
    yyjson_mut_val* out = b.type("object");
    if (!type.doc.empty()) {
        b.setString(out, "description", prose(type.doc));
    }
    b.set(out, "additionalProperties", b.no());
    yyjson_mut_val* properties = b.object();
    for (const Field& field : type.fields) {
        if (field.kind == FieldKind::Padding) {
            continue;
        }
        yyjson_mut_val* schema = elementSchema(b, field, inlined);
        if (field.count != 0) {
            schema = b.fixedArray(schema, field.count);
        }
        if (!field.doc.empty()) {
            // The type may have a description of its own.
            const yyjson_mut_val* own = yyjson_mut_obj_remove_key(schema, "description");
            b.setString(schema, "description",
                        own != nullptr ? std::format("{} {}", field.doc, yyjson_mut_get_str(own))
                                       : field.doc);
        }
        if (field.defaultJson) {
            b.set(schema, "default", b.parse(*field.defaultJson));
        }
        b.setKeyCopy(properties, field.name, schema);
    }
    b.set(out, "properties", properties);
    return out;
}

/// "RigidBody" -> "rigid_body".
std::string snakeCase(const std::string& name) {
    std::string out;
    for (const char c : name) {
        if (c >= 'A' && c <= 'Z') {
            if (!out.empty()) {
                out += '_';
            }
            out += static_cast<char>(c - 'A' + 'a');
        } else {
            out += c;
        }
    }
    return out;
}

} // namespace

std::string emitJsonSchema(const Schema& schema) {
    Builder b;
    yyjson_mut_val* root = b.object();
    b.setString(root, "$schema", "https://json-schema.org/draft/2020-12/schema");
    b.setString(root, "$id", std::format("kagami:scene/v{}", schema.version));
    b.setString(root, "title",
                std::format("Kagami source scene, schema version {} (generated by "
                            "tools/schemac from {})",
                            schema.version, schema.source.generic_string()));
    b.set(root, "type", b.text("object"));

    yyjson_mut_val* defs = b.object();
    for (const Enum& entry : schema.enums) {
        b.setKeyCopy(defs, entry.name, enumSchema(b, entry));
    }
    yyjson_mut_val* components = b.object();
    yyjson_mut_val* resources = b.object();
    for (const Struct& type : schema.structs) {
        b.setKeyCopy(defs, type.name, structSchema(b, type, false));
        if (type.component) {
            b.setKeyCopy(components, type.name, b.ref(type.name));
        }
        if (type.resource) {
            b.setKeyCopy(resources, type.name, b.ref(type.name));
        }
    }

    yyjson_mut_val* version = b.object();
    b.setUint(version, "const", schema.version);
    yyjson_mut_val* resourceObject = b.type("object");
    b.set(resourceObject, "additionalProperties", b.no());
    b.set(resourceObject, "properties", resources);
    yyjson_mut_val* componentObject = b.type("object");
    b.set(componentObject, "additionalProperties", b.no());
    b.set(componentObject, "properties", components);
    yyjson_mut_val* id = b.type("integer");
    b.setUint(id, "minimum", 1);
    b.setString(id, "description", "Scene-local entity id; entity fields refer to it.");
    yyjson_mut_val* entityProperties = b.object();
    b.set(entityProperties, "id", id);
    b.set(entityProperties, "components", componentObject);
    yyjson_mut_val* entity = b.type("object");
    b.set(entity, "additionalProperties", b.no());
    yyjson_mut_val* entityRequired = b.array();
    yyjson_mut_arr_append(entityRequired, b.text("id"));
    b.set(entity, "required", entityRequired);
    b.set(entity, "properties", entityProperties);
    yyjson_mut_val* entities = b.type("array");
    b.set(entities, "items", entity);

    yyjson_mut_val* properties = b.object();
    b.set(properties, "schema_version", version);
    b.set(properties, "resources", resourceObject);
    b.set(properties, "entities", entities);
    yyjson_mut_val* required = b.array();
    yyjson_mut_arr_append(required, b.text("schema_version"));
    yyjson_mut_arr_append(required, b.text("entities"));
    b.set(root, "additionalProperties", b.no());
    b.set(root, "required", required);
    b.set(root, "properties", properties);
    b.set(root, "$defs", defs);
    return b.write(root);
}

std::string emitMcpSchemas(const Schema& schema) {
    std::string entries;
    std::size_t count = 0;
    for (const Struct& type : schema.structs) {
        if (!type.component && !type.resource) {
            continue;
        }
        Builder b;
        std::string json = b.write(structSchema(b, type, true), YYJSON_WRITE_NOFLAG);
        json.pop_back(); // the trailing newline
        entries +=
            std::format("    StructSchema{{.name = \"{}\", .key = \"{}\", .component = {}, "
                        ".resource = {},\n                 .json = R\"json({})json\"}},\n",
                        type.name, snakeCase(type.name), type.component, type.resource, json);
        ++count;
    }
    return std::format(R"(// SPDX-License-Identifier: Apache-2.0
// Generated by tools/schemac from {}. Do not edit.
// clang-format off
#pragma once

// Self-contained JSON Schemas (references inlined) of the components and resources, from which
// the MCP tool input schemas are built (Charter §21, docs/mcp.md).

#include <array>
#include <string_view>

namespace kagami::agent_mcp::generated {{

struct StructSchema {{
    std::string_view name; ///< Struct name, also its key in scene files and tool arguments.
    std::string_view key;  ///< snake_case name, used in tool names.
    bool component = false;
    bool resource = false;
    std::string_view json;
}};

inline constexpr std::array<StructSchema, {}> kStructSchemas{{{{
{}}}}};

}} // namespace kagami::agent_mcp::generated
)",
                       schema.source.generic_string(), count, entries);
}

} // namespace kagami::schemac

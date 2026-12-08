// SPDX-License-Identifier: Apache-2.0
// JSON Schema (draft 2020-12) of the source scene format for component schemas
// (Charter §19.2-19.3): validation for hand- and LLM-authored scenes, reused by MCP in Phase 6.

#include "model.hpp"

#include <yyjson.h>

#include <cstdlib>
#include <format>
#include <memory>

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
    std::string write(yyjson_mut_val* root) {
        yyjson_mut_doc_set_root(doc_.get(), root);
        std::size_t length = 0;
        char* text = yyjson_mut_write(doc_.get(), YYJSON_WRITE_PRETTY_TWO_SPACES, &length);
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

yyjson_mut_val* elementSchema(Builder& b, const Field& field) {
    const auto numbers = [&b](std::uint32_t n) { return b.fixedArray(b.type("number"), n); };
    switch (field.kind) {
    case FieldKind::Float:
    case FieldKind::Double:
        return b.type("number");
    case FieldKind::Int32:
        return b.type("integer");
    case FieldKind::UInt32:
    case FieldKind::UInt64:
    case FieldKind::Entity: {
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
    case FieldKind::Struct:
        return b.ref(field.type);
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

yyjson_mut_val* structSchema(Builder& b, const Struct& type) {
    yyjson_mut_val* out = b.type("object");
    if (!type.doc.empty()) {
        b.setString(out, "description", type.doc);
    }
    b.set(out, "additionalProperties", b.no());
    yyjson_mut_val* properties = b.object();
    for (const Field& field : type.fields) {
        if (field.kind == FieldKind::Padding) {
            continue;
        }
        yyjson_mut_val* schema = elementSchema(b, field);
        if (field.count != 0) {
            schema = b.fixedArray(schema, field.count);
        }
        if (!field.doc.empty()) {
            b.setString(schema, "description", field.doc);
        }
        if (field.defaultJson) {
            b.set(schema, "default", b.parse(*field.defaultJson));
        }
        b.setKeyCopy(properties, field.name, schema);
    }
    b.set(out, "properties", properties);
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
        yyjson_mut_val* names = b.array();
        for (const EnumValue& item : entry.values) {
            yyjson_mut_arr_append(names, b.text(item.name));
        }
        yyjson_mut_val* def = b.object();
        if (!entry.doc.empty()) {
            b.setString(def, "description", entry.doc);
        }
        b.set(def, "enum", names);
        b.setKeyCopy(defs, entry.name, def);
    }
    yyjson_mut_val* components = b.object();
    yyjson_mut_val* resources = b.object();
    for (const Struct& type : schema.structs) {
        b.setKeyCopy(defs, type.name, structSchema(b, type));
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

} // namespace kagami::schemac

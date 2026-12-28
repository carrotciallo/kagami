// SPDX-License-Identifier: Apache-2.0
#pragma once

// In-memory schema model for tools/schemac (docs/data_model.md §1): parsed from the JSON schema
// files, with scalar-layout offsets and explicit padding already resolved.

#include <kagami/core/error.hpp>
#include <kagami/core/reflection.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace kagami::schemac {

struct Constant {
    std::string name;
    std::string type;  ///< uint32, int32 or float.
    std::string value; ///< Literal digits (or "bit" shift amount when isBit).
    bool isBit = false;
    std::string doc;
};

struct EnumValue {
    std::string name;
    std::uint32_t value = 0;
    std::string doc;
};

struct Enum {
    std::string name;
    std::string doc;
    std::string slangPrefix; ///< Slang constants are <prefix><Value>.
    std::vector<EnumValue> values;
};

struct Struct;

/// reflect::FieldHints as C++ and by name.
struct Hints {
    std::string use; ///< Enumerator of reflect::FieldUse; empty for a plain value.
    std::optional<std::string> least;
    std::optional<std::string> most;
    std::string unit;
    std::string asset;
    std::uint32_t whenField = 0; ///< Index in Struct::fields.
    std::uint32_t whenValues = 0;
};

struct Field {
    std::string name;
    std::string type; ///< Schema type name (float3, address, an enum or struct name, ...).
    reflect::FieldKind kind = reflect::FieldKind::Float;
    std::uint32_t count = 0; ///< Array length; 0 for a single value.
    std::string countName;   ///< Constant naming the array length, if the schema used one.
    std::uint32_t offset = 0;
    std::uint32_t size = 0; ///< Whole field.
    std::uint32_t alignment = 0;
    std::string pointee; ///< address: Slang pointee type, empty for uint64_t.
    std::string doc;
    std::optional<std::string> defaultCpp;  ///< C++ default member initializer.
    std::optional<std::string> defaultJson; ///< Same default as JSON text.
    const Struct* structType = nullptr;
    const Enum* enumType = nullptr;
    Hints hints;
};

struct Struct {
    std::string name;
    std::string doc;
    bool gpu = false;
    bool component = false;
    bool resource = false;
    bool pushConstant = false;
    std::uint32_t stride = 0;  ///< Declared array stride, 0 if none.
    std::vector<Field> fields; ///< Includes generated padding fields.
    std::uint32_t size = 0;
    std::uint32_t alignment = 1;

    /// CPU structs get binary serializers; GPU structs travel as raw bytes.
    [[nodiscard]] bool serializable() const noexcept { return !gpu; }
};

struct Outputs {
    std::string cpp;
    std::string slang;
    std::string jsonSchema;
    std::string mcp; ///< C++ header of self-contained per-struct JSON Schemas for MCP tools.
};

struct Schema {
    std::filesystem::path source; ///< Relative to the repository root.
    std::string module;
    std::string name;
    std::string cppNamespace;
    std::uint32_t version = 0; ///< Scene schema version (component schemas only).
    std::vector<std::string> doc;
    std::vector<std::string> imports;     ///< Schema names in the same module.
    std::vector<std::string> cppIncludes; ///< Extra <...> includes for the C++ header.
    std::vector<Constant> constants;
    std::vector<Enum> enums;
    std::vector<Struct> structs;
    Outputs outputs;
};

/// Every schema of one generator run; structs and enums are shared across files by name.
struct Model {
    std::vector<Schema> schemas;
    std::map<std::string, const Struct*, std::less<>> structs;
    std::map<std::string, const Enum*, std::less<>> enums;
};

/// Parses `files` (paths relative to `root`) and resolves layouts. Fails on unknown types,
/// duplicate names or layout rule violations.
[[nodiscard]] Result<Model> loadModel(const std::filesystem::path& root,
                                      const std::vector<std::filesystem::path>& files);

[[nodiscard]] std::string emitCpp(const Schema& schema);
/// Appends write()/read() for one serializable struct (used by emitCpp).
void emitSerializer(std::string& out, const Struct& type);
[[nodiscard]] std::string emitSlang(const Schema& schema);
[[nodiscard]] std::string emitJsonSchema(const Schema& schema);
[[nodiscard]] std::string emitMcpSchemas(const Schema& schema);

} // namespace kagami::schemac

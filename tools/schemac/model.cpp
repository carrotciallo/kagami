// SPDX-License-Identifier: Apache-2.0
// Schema parsing and scalar-layout resolution (docs/data_model.md §1, RFC 0001 §4.4).

#include "model.hpp"

#include <kagami/core/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <set>
#include <string_view>

namespace kagami::schemac {
namespace {

using reflect::FieldKind;

struct Primitive {
    std::string_view name;
    FieldKind kind;
    std::uint32_t size;
    std::uint32_t alignment;
    bool gpu; ///< Allowed in GPU structs.
    bool cpu; ///< Allowed in CPU structs.
};

constexpr std::array kPrimitives{
    Primitive{"float", FieldKind::Float, 4, 4, true, true},
    Primitive{"double", FieldKind::Double, 8, 8, false, true},
    Primitive{"int32", FieldKind::Int32, 4, 4, true, true},
    Primitive{"uint32", FieldKind::UInt32, 4, 4, true, true},
    Primitive{"uint64", FieldKind::UInt64, 8, 8, false, true},
    Primitive{"float2", FieldKind::Float2, 8, 4, true, true},
    Primitive{"float3", FieldKind::Float3, 12, 4, true, true},
    Primitive{"float4", FieldKind::Float4, 16, 4, true, true},
    Primitive{"double3", FieldKind::Double3, 24, 8, false, true},
    Primitive{"quat", FieldKind::Quat, 16, 4, false, true},
    Primitive{"uint2", FieldKind::UInt2, 8, 4, true, false},
    Primitive{"uint3", FieldKind::UInt3, 12, 4, true, false},
    Primitive{"uint4", FieldKind::UInt4, 16, 4, true, false},
    Primitive{"float3x3", FieldKind::Float3x3, 36, 4, true, false},
    Primitive{"float3x4", FieldKind::Float3x4, 48, 4, true, false},
    Primitive{"float4x4", FieldKind::Float4x4, 64, 4, true, false},
    Primitive{"address", FieldKind::Address, 8, 8, true, false},
    Primitive{"guid", FieldKind::Guid, 16, 8, false, true},
    Primitive{"entity", FieldKind::Entity, 8, 4, false, true},
    Primitive{"string64", FieldKind::String64, 64, 1, false, true},
};

const Primitive* findPrimitive(std::string_view name) {
    // A loop, not ranges::find: std::array iterators are pointers in libstdc++ (where
    // clang-tidy wants `auto*`) but class types in MSVC's STL.
    for (const Primitive& primitive : kPrimitives) {
        if (primitive.name == name) {
            return &primitive;
        }
    }
    return nullptr;
}

std::unexpected<Error> fail(const std::filesystem::path& file, std::string_view what) {
    return makeError(ErrorCode::InvalidArgument,
                     std::format("{}: {}", file.generic_string(), what));
}

std::string_view str(yyjson_val const* object, const char* key) {
    yyjson_val const* value = yyjson_obj_get(object, key);
    const char* text = yyjson_get_str(value);
    return text != nullptr ? std::string_view(text, yyjson_get_len(value)) : std::string_view();
}

Result<std::vector<std::string>> strings(const std::filesystem::path& file, yyjson_val const* array,
                                         std::string_view what) {
    std::vector<std::string> out;
    if (array == nullptr) {
        return out;
    }
    if (!yyjson_is_arr(array)) {
        return fail(file, std::format("{}: expected an array of strings", what));
    }
    yyjson_val const* item = nullptr;
    std::size_t index = 0;
    std::size_t max = 0;
    yyjson_arr_foreach(array, index, max, item) {
        if (!yyjson_is_str(item)) {
            return fail(file, std::format("{}: expected an array of strings", what));
        }
        out.emplace_back(yyjson_get_str(item), yyjson_get_len(item));
    }
    return out;
}

/// Reads an optional `doc` property: either a string or an array of lines (joined with '\n').
Result<std::string> docText(const std::filesystem::path& file, yyjson_val const* object,
                            std::string_view where) {
    yyjson_val const* value = yyjson_obj_get(object, "doc");
    if (value == nullptr) {
        return std::string{};
    }
    if (yyjson_is_str(value)) {
        return std::string(yyjson_get_str(value), yyjson_get_len(value));
    }
    if (!yyjson_is_arr(value)) {
        return fail(file, std::format("{}: doc must be a string or an array of strings", where));
    }
    std::string out;
    yyjson_val const* item = nullptr;
    std::size_t index = 0;
    std::size_t max = 0;
    yyjson_arr_foreach(value, index, max, item) {
        if (!yyjson_is_str(item)) {
            return fail(file,
                        std::format("{}: doc must be a string or an array of strings", where));
        }
        if (index != 0) {
            out += '\n';
        }
        out.append(yyjson_get_str(item), yyjson_get_len(item));
    }
    return out;
}

/// Shortest round-trip decimal for a float or double literal.
std::string number(double value, bool isFloat) {
    std::string text =
        isFloat ? std::format("{}", static_cast<float>(value)) : std::format("{}", value);
    if (text.find_first_of(".e") == std::string::npos) {
        text += ".0";
    }
    return isFloat ? text + "F" : text;
}

Result<double> readReal(const std::filesystem::path& file, yyjson_val const* value,
                        std::string_view what, bool isFloat = false) {
    if (!yyjson_is_num(value)) {
        return fail(file, std::format("{}: expected a number", what));
    }
    const double real = yyjson_get_num(value);
    if (!std::isfinite(real) || (isFloat && !std::isfinite(static_cast<float>(real)))) {
        return fail(file, std::format("{}: number must be finite", what));
    }
    return real;
}

Result<std::int32_t> readInt32(const std::filesystem::path& file, yyjson_val const* value,
                               std::string_view what) {
    if (yyjson_is_uint(value)) {
        const std::uint64_t raw = yyjson_get_uint(value);
        if (raw <= static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
            return static_cast<std::int32_t>(raw);
        }
        return fail(file, std::format("{}: integer out of int32 range", what));
    }
    if (yyjson_is_sint(value)) {
        const std::int64_t raw = yyjson_get_sint(value);
        if (raw >= std::numeric_limits<std::int32_t>::min() &&
            raw <= std::numeric_limits<std::int32_t>::max()) {
            return static_cast<std::int32_t>(raw);
        }
        return fail(file, std::format("{}: integer out of int32 range", what));
    }
    return fail(file, std::format("{}: expected an int32", what));
}

Result<std::uint32_t> readUint32(const std::filesystem::path& file, yyjson_val const* value,
                                 std::string_view what) {
    if (!yyjson_is_uint(value)) {
        return fail(file, std::format("{}: expected a non-negative uint32", what));
    }
    const std::uint64_t raw = yyjson_get_uint(value);
    if (raw > std::numeric_limits<std::uint32_t>::max()) {
        return fail(file, std::format("{}: integer out of uint32 range", what));
    }
    return static_cast<std::uint32_t>(raw);
}

Result<std::uint64_t> readUint64(const std::filesystem::path& file, yyjson_val const* value,
                                 std::string_view what) {
    if (!yyjson_is_uint(value)) {
        return fail(file, std::format("{}: expected a non-negative uint64", what));
    }
    return yyjson_get_uint(value);
}

/// What an author can do with a field, apart from "when".
Result<void> parseHints(Field& field, yyjson_val const* item, const std::filesystem::path& file) {
    using namespace std::string_view_literals;
    constexpr std::array kUses{std::pair{"radians"sv, "Radians"sv},
                               std::pair{"flag"sv, "Flag"sv},
                               std::pair{"bits"sv, "Bits"sv},
                               std::pair{"color"sv, "Color"sv},
                               std::pair{"color709"sv, "ColorRec709"sv},
                               std::pair{"radiance"sv, "Radiance"sv},
                               std::pair{"state"sv, "State"sv}};
    if (const std::string_view use = str(item, "use"); !use.empty()) {
        const auto* known =
            std::ranges::find(kUses, use, &std::pair<std::string_view, std::string_view>::first);
        if (known == kUses.end()) {
            return fail(file, std::format("{}: unknown use \"{}\"", field.name, use));
        }
        field.hints.use = known->second;
    }
    for (const auto& [key, limit] :
         {std::pair{"min", &field.hints.least}, std::pair{"max", &field.hints.most}}) {
        yyjson_val const* value = yyjson_obj_get(item, key);
        if (yyjson_equals_str(value, "pi")) {
            *limit = "std::numbers::pi";
        } else if (value != nullptr) {
            const auto parsed = readReal(file, value, field.name + " " + key);
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            *limit = number(*parsed, false);
        }
    }
    field.hints.unit = str(item, "unit");
    field.hints.asset = str(item, "asset");
    if (!field.hints.asset.empty() && field.kind != FieldKind::Guid &&
        field.kind != FieldKind::String64) {
        return fail(file, field.name + ": only a guid or a string64 names an asset");
    }
    return {};
}

/// The "when" of the fields, which names other fields, also later ones: {"kind": ["Spot"]}.
Result<void> resolveConditions(Struct& target, yyjson_val const* json,
                               const std::filesystem::path& file) {
    yyjson_val const* item = nullptr;
    std::size_t index = 0;
    std::size_t max = 0;
    yyjson_arr_foreach(yyjson_obj_get(json, "fields"), index, max, item) {
        yyjson_val const* when = yyjson_obj_get(item, "when");
        if (when == nullptr) {
            continue;
        }
        const std::string where = target.name + "." + std::string(str(item, "name"));
        yyjson_obj_iter members = yyjson_obj_iter_with(when);
        yyjson_val* key = yyjson_obj_iter_next(&members);
        const auto other = std::ranges::find(
            target.fields, key == nullptr ? "" : yyjson_get_str(key), &Field::name);
        if (yyjson_obj_size(when) != 1 || other == target.fields.end() ||
            other->enumType == nullptr) {
            return fail(file, where + ": when needs one enum field of the struct");
        }
        Hints& hints = std::ranges::find(target.fields, str(item, "name"), &Field::name)->hints;
        hints.whenField = static_cast<std::uint32_t>(other - target.fields.begin());
        yyjson_val const* name = nullptr;
        std::size_t at = 0;
        std::size_t count = 0;
        yyjson_arr_foreach(yyjson_obj_iter_get_val(key), at, count, name) {
            const auto& values = other->enumType->values;
            const auto value = std::ranges::find(
                values, yyjson_is_str(name) ? yyjson_get_str(name) : "", &EnumValue::name);
            if (value == values.end() || value->value >= 32U) {
                return fail(file, where + ": when names an unknown value");
            }
            hints.whenValues |= 1U << value->value;
        }
        if (hints.whenValues == 0) {
            return fail(file, where + ": when names no value");
        }
    }
    return {};
}

class Loader {
public:
    explicit Loader(std::filesystem::path root) : root_(std::move(root)) {}

    Result<void> parse(const std::filesystem::path& file);
    Result<void> resolve();
    Model take() { return std::move(model_); }

private:
    static Result<void> parseHeader(Schema& schema, yyjson_val* object);
    Result<void> resolveStruct(Struct& target, yyjson_val* json, const Schema& schema);
    static Result<void> parseDefault(Field& field, yyjson_val* value, const Schema& schema);

    std::filesystem::path root_;
    Model model_;
    std::vector<json::Doc> docs_;
    std::vector<yyjson_val*> structArrays_; ///< Per schema, parallel to model_.schemas.
};

Result<void> Loader::parse(const std::filesystem::path& file) {
    std::ifstream stream(root_ / file, std::ios::binary);
    if (!stream) {
        return fail(file, "cannot open");
    }
    const std::string text{std::istreambuf_iterator<char>(stream),
                           std::istreambuf_iterator<char>()};
    auto read = json::read(text);
    if (!read) {
        return fail(file, read.error().message);
    }
    json::Doc doc = std::move(*read);
    yyjson_val* object = yyjson_doc_get_root(doc.get());
    if (auto key = json::unknownKey(object,
                                    {"module", "name", "namespace", "version", "doc", "imports",
                                     "cpp_includes", "constants", "enums", "structs", "outputs"})) {
        return fail(file, "unknown key '" + *key + "'");
    }
    Schema& schema = model_.schemas.emplace_back();
    schema.source = file;
    if (auto parsed = parseHeader(schema, object); !parsed) {
        return parsed;
    }
    structArrays_.push_back(yyjson_obj_get(object, "structs"));
    docs_.push_back(std::move(doc));
    return {};
}

Result<void> Loader::parseHeader(Schema& schema, yyjson_val* object) {
    const std::filesystem::path& file = schema.source;
    schema.module = str(object, "module");
    schema.name = str(object, "name");
    schema.cppNamespace = str(object, "namespace");
    if (schema.module.empty() || schema.name.empty() || schema.cppNamespace.empty()) {
        return fail(file, "module, name and namespace are required");
    }
    if (yyjson_val const* version = yyjson_obj_get(object, "version")) {
        const auto parsed = readUint32(file, version, "version");
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        schema.version = *parsed;
    }
    auto schemaDoc = strings(file, yyjson_obj_get(object, "doc"), "doc");
    if (!schemaDoc) {
        return std::unexpected(schemaDoc.error());
    }
    schema.doc = std::move(*schemaDoc);
    auto imports = strings(file, yyjson_obj_get(object, "imports"), "imports");
    if (!imports) {
        return std::unexpected(imports.error());
    }
    schema.imports = std::move(*imports);
    auto cppIncludes = strings(file, yyjson_obj_get(object, "cpp_includes"), "cpp_includes");
    if (!cppIncludes) {
        return std::unexpected(cppIncludes.error());
    }
    schema.cppIncludes = std::move(*cppIncludes);
    yyjson_val const* outputs = yyjson_obj_get(object, "outputs");
    schema.outputs = Outputs{.cpp = std::string(str(outputs, "cpp")),
                             .slang = std::string(str(outputs, "slang")),
                             .jsonSchema = std::string(str(outputs, "json_schema")),
                             .mcp = std::string(str(outputs, "mcp"))};
    if (schema.outputs.cpp.empty()) {
        return fail(file, "outputs.cpp is required");
    }

    yyjson_val const* item = nullptr;
    std::size_t index = 0;
    std::size_t max = 0;
    yyjson_arr_foreach(yyjson_obj_get(object, "constants"), index, max, item) {
        if (auto key = json::unknownKey(item, {"name", "type", "value", "bit", "doc"})) {
            return fail(file, "constant: unknown key '" + *key + "'");
        }
        Constant constant{.name = std::string(str(item, "name")),
                          .type = std::string(str(item, "type"))};
        auto doc = docText(file, item, "constant " + constant.name);
        if (!doc) {
            return std::unexpected(doc.error());
        }
        constant.doc = std::move(*doc);
        if (yyjson_val const* bit = yyjson_obj_get(item, "bit")) {
            const auto parsed = readUint32(file, bit, "constant " + constant.name + " bit");
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            if (*parsed >= 32U) {
                return fail(file, "constant " + constant.name + ": bit must be < 32");
            }
            constant.isBit = true;
            constant.value = std::to_string(*parsed);
        } else {
            yyjson_val const* value = yyjson_obj_get(item, "value");
            const std::string what = "constant " + constant.name;
            if (constant.type == "float") {
                const auto parsed = readReal(file, value, what, true);
                if (!parsed) {
                    return std::unexpected(parsed.error());
                }
                constant.value = number(*parsed, true);
            } else if (constant.type == "int32") {
                const auto parsed = readInt32(file, value, what);
                if (!parsed) {
                    return std::unexpected(parsed.error());
                }
                constant.value = std::to_string(*parsed);
            } else if (constant.type == "uint32") {
                const auto parsed = readUint32(file, value, what);
                if (!parsed) {
                    return std::unexpected(parsed.error());
                }
                constant.value = std::to_string(*parsed);
            } else {
                return fail(file,
                            "constant " + constant.name + ": type must be uint32/int32/float");
            }
        }
        schema.constants.push_back(std::move(constant));
    }
    yyjson_arr_foreach(yyjson_obj_get(object, "enums"), index, max, item) {
        if (auto key = json::unknownKey(item, {"name", "doc", "slang_prefix", "values"})) {
            return fail(file, "enum: unknown key '" + *key + "'");
        }
        Enum& entry =
            schema.enums.emplace_back(Enum{.name = std::string(str(item, "name")),
                                           .slangPrefix = std::string(str(item, "slang_prefix"))});
        auto doc = docText(file, item, "enum " + entry.name);
        if (!doc) {
            return std::unexpected(doc.error());
        }
        entry.doc = std::move(*doc);
        yyjson_val const* value = nullptr;
        std::size_t valueIndex = 0;
        std::size_t valueMax = 0;
        yyjson_arr_foreach(yyjson_obj_get(item, "values"), valueIndex, valueMax, value) {
            // Values are contiguous from 0, so readers can range-check with one compare.
            entry.values.push_back(EnumValue{.name = std::string(str(value, "name")),
                                             .value = static_cast<std::uint32_t>(valueIndex),
                                             .doc = std::string(str(value, "doc"))});
        }
        if (entry.values.empty()) {
            return fail(file, "enum " + entry.name + " has no values");
        }
    }
    return {};
}

Result<std::string> vectorDefault(const std::filesystem::path& file, std::string_view fieldName,
                                  const yyjson_val* value, std::string_view type,
                                  std::size_t components, bool isFloat) {
    if (!yyjson_is_arr(value) || yyjson_arr_size(value) != components) {
        return fail(file, std::format("{}: default needs {} numbers", fieldName, components));
    }
    std::string cpp = std::string(type) + "{";
    for (std::size_t i = 0; i < components; ++i) {
        const auto parsed =
            readReal(file, yyjson_arr_get(value, i), std::format("{} default", fieldName), isFloat);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        cpp += (i == 0 ? "" : ", ") + number(*parsed, isFloat);
    }
    return cpp + "}";
}

Result<void> Loader::parseDefault(Field& field, yyjson_val* value, const Schema& schema) {
    const std::filesystem::path& file = schema.source;
    const auto setVector = [&](std::string_view type, std::size_t components,
                               bool isFloat) -> Result<void> {
        auto cpp = vectorDefault(file, field.name, value, type, components, isFloat);
        if (!cpp) {
            return std::unexpected(cpp.error());
        }
        field.defaultCpp = std::move(*cpp);
        return {};
    };
    Result<void> result;
    switch (field.kind) {
    case FieldKind::Float:
    case FieldKind::Double: {
        // "pi" names the exact constant (a float literal of pi trips modernize-use-std-numbers).
        if (yyjson_equals_str(value, "pi")) {
            field.defaultCpp =
                field.kind == FieldKind::Float ? "std::numbers::pi_v<float>" : "std::numbers::pi";
            field.defaultJson = "3.141592653589793";
            return {};
        }
        const auto parsed =
            readReal(file, value, field.name + " default", field.kind == FieldKind::Float);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        field.defaultCpp = number(*parsed, field.kind == FieldKind::Float);
        break;
    }
    case FieldKind::Int32: {
        const auto parsed = readInt32(file, value, field.name + " default");
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        field.defaultCpp = std::to_string(*parsed);
        break;
    }
    case FieldKind::UInt32: {
        const auto parsed = readUint32(file, value, field.name + " default");
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        field.defaultCpp = std::to_string(*parsed) + "U";
        break;
    }
    case FieldKind::UInt64: {
        const auto parsed = readUint64(file, value, field.name + " default");
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        field.defaultCpp = std::to_string(*parsed) + "U";
        break;
    }
    case FieldKind::Float2:
        result = setVector("Vec2", 2, true);
        break;
    case FieldKind::Float3:
        result = setVector("Vec3", 3, true);
        break;
    case FieldKind::Float4:
        result = setVector("Vec4", 4, true);
        break;
    case FieldKind::Double3:
        result = setVector("Vec3d", 3, false);
        break;
    case FieldKind::Quat:
        result = setVector("Quat", 4, true);
        break;
    case FieldKind::Enum: {
        if (!yyjson_is_str(value)) {
            return fail(file, field.name + ": enum default must be a string");
        }
        const std::string_view name(yyjson_get_str(value), yyjson_get_len(value));
        if (std::ranges::find(field.enumType->values, name, &EnumValue::name) ==
            field.enumType->values.end()) {
            return fail(file, field.name + ": unknown enum default");
        }
        field.defaultCpp = field.type + "::" + std::string(name);
        break;
    }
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
    case FieldKind::Struct:
    case FieldKind::Padding:
        return fail(file, field.name + ": type " + field.type + " takes no default");
    }
    if (!result) {
        return result;
    }
    std::size_t length = 0;
    char* json = yyjson_val_write(value, 0, &length);
    field.defaultJson = std::string(json, length);
    std::free(json); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory): yyjson
                     // allocates with malloc
    return {};
}

Result<void> Loader::resolveStruct(Struct& target, yyjson_val* json, const Schema& schema) {
    const std::filesystem::path& file = schema.source;
    if (auto key = json::unknownKey(json, {"name", "doc", "gpu", "component", "resource",
                                           "push_constant", "stride", "fields"})) {
        return fail(file, "struct: unknown key '" + *key + "'");
    }
    target.name = str(json, "name");
    const std::string where = "struct " + target.name;
    auto doc = docText(file, json, where);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    target.doc = std::move(*doc);
    target.gpu = yyjson_get_bool(yyjson_obj_get(json, "gpu"));
    target.component = yyjson_get_bool(yyjson_obj_get(json, "component"));
    target.resource = yyjson_get_bool(yyjson_obj_get(json, "resource"));
    target.pushConstant = yyjson_get_bool(yyjson_obj_get(json, "push_constant"));
    if (yyjson_val const* stride = yyjson_obj_get(json, "stride")) {
        const auto parsed = readUint32(file, stride, where + " stride");
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        target.stride = *parsed;
    }

    std::uint32_t offset = 0;
    std::uint32_t paddings = 0;
    const auto pad = [&](std::uint32_t bytes) -> Result<void> {
        if (bytes % 4 != 0) {
            return fail(file, where + ": padding of " + std::to_string(bytes) +
                                  " bytes is not a whole number of uint32 words");
        }
        target.fields.push_back(Field{.name = "padding",
                                      .type = "uint32",
                                      .kind = FieldKind::Padding,
                                      .count = bytes == 4 ? 0 : bytes / 4,
                                      .offset = offset,
                                      .size = bytes,
                                      .alignment = 4});
        offset += bytes;
        ++paddings;
        return {};
    };

    yyjson_val const* item = nullptr;
    std::size_t index = 0;
    std::size_t max = 0;
    yyjson_arr_foreach(yyjson_obj_get(json, "fields"), index, max, item) {
        if (auto key = json::unknownKey(item, {"name", "type", "count", "pointee", "doc", "default",
                                               "use", "min", "max", "unit", "asset", "when"})) {
            return fail(file, where + ": field: unknown key '" + *key + "'");
        }
        Field field{.name = std::string(str(item, "name")),
                    .type = std::string(str(item, "type")),
                    .pointee = std::string(str(item, "pointee")),
                    .doc = std::string(str(item, "doc"))};
        // An array length is a number or the name of a uint32 constant of this schema.
        if (yyjson_val const* count = yyjson_obj_get(item, "count"); yyjson_is_str(count)) {
            field.countName = str(item, "count");
            const auto constant =
                std::ranges::find(schema.constants, field.countName, &Constant::name);
            if (constant == schema.constants.end() || constant->type != "uint32" ||
                constant->isBit) {
                return fail(file, where + "." + field.name + ": count names no uint32 constant");
            }
            field.count = static_cast<std::uint32_t>(std::stoul(constant->value));
            if (field.count == 0) {
                return fail(file, where + "." + field.name + ": count must be >= 1");
            }
        } else if (count != nullptr) {
            const auto parsed = readUint32(file, count, where + "." + field.name + " count");
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            if (*parsed == 0) {
                return fail(file, where + "." + field.name + ": count must be >= 1");
            }
            field.count = *parsed;
        }
        std::uint32_t elementSize = 0;
        if (const Primitive* primitive = findPrimitive(field.type)) {
            if (target.gpu ? !primitive->gpu : !primitive->cpu) {
                return fail(file, where + "." + field.name + ": type " + field.type +
                                      " not allowed in a " + (target.gpu ? "GPU" : "CPU") +
                                      " struct");
            }
            field.kind = primitive->kind;
            elementSize = primitive->size;
            field.alignment = primitive->alignment;
        } else if (auto const found = model_.structs.find(field.type);
                   found != model_.structs.end()) {
            if (found->second->gpu != target.gpu) {
                return fail(file, where + "." + field.name + ": mixes GPU and CPU structs");
            }
            field.kind = FieldKind::Struct;
            field.structType = found->second;
            elementSize = found->second->size;
            field.alignment = found->second->alignment;
        } else if (auto const e = model_.enums.find(field.type);
                   e != model_.enums.end() && !target.gpu) {
            field.kind = FieldKind::Enum;
            field.enumType = e->second;
            elementSize = 4;
            field.alignment = 4;
        } else {
            return fail(file, where + "." + field.name + ": unknown type " + field.type +
                                  " (structs must be declared before use)");
        }
        if (!field.pointee.empty() && field.kind != FieldKind::Address) {
            return fail(file, where + "." + field.name + ": pointee needs type address");
        }
        if (yyjson_val* value = yyjson_obj_get(item, "default")) {
            if (target.gpu) {
                return fail(file, where + "." + field.name + ": GPU structs take no defaults");
            }
            if (field.count != 0) {
                return fail(file, where + "." + field.name + ": array fields take no defaults");
            }
            if (auto parsed = parseDefault(field, value, schema); !parsed) {
                return parsed;
            }
        }
        if (auto parsed = parseHints(field, item, file); !parsed) {
            return parsed;
        }
        if (offset % field.alignment != 0) {
            if (auto padded = pad(field.alignment - (offset % field.alignment)); !padded) {
                return padded;
            }
        }
        field.offset = offset;
        field.size = elementSize * std::max<std::uint32_t>(field.count, 1);
        offset += field.size;
        target.alignment = std::max(target.alignment, field.alignment);
        target.fields.push_back(std::move(field));
    }
    if (target.fields.empty()) {
        return fail(file, where + " has no fields");
    }
    if (auto resolved = resolveConditions(target, json, file); !resolved) {
        return resolved;
    }
    // Round the tail to the struct alignment (and the declared stride) with explicit padding, so
    // C++ sizeof, the Slang scalar size and the array stride all agree.
    std::uint32_t size = (offset + target.alignment - 1) / target.alignment * target.alignment;
    if (target.stride != 0) {
        if (target.stride < size || target.stride % target.alignment != 0) {
            return fail(file, where + ": stride " + std::to_string(target.stride) +
                                  " is below the size or misaligned");
        }
        size = target.stride;
    }
    if (size > offset) {
        if (auto padded = pad(size - offset); !padded) {
            return padded;
        }
    }
    target.size = size;
    std::uint32_t paddingIndex = 0;
    for (Field& field : target.fields) {
        if (field.kind == FieldKind::Padding && paddings > 1) {
            field.name = "padding" + std::to_string(paddingIndex++);
        }
    }
    std::set<std::string, std::less<>> names;
    for (const Field& field : target.fields) {
        if (!names.insert(field.name).second) {
            return fail(file, where + ": duplicate field " + field.name);
        }
    }
    return {};
}

Result<void> Loader::resolve() {
    // Register enums first: they are leaf types and any struct may use them.
    for (Schema const& schema : model_.schemas) {
        for (const Enum& entry : schema.enums) {
            if (!model_.enums.emplace(entry.name, &entry).second) {
                return fail(schema.source, "duplicate enum " + entry.name);
            }
        }
    }
    // Structs resolve in declaration order, files in command-line order.
    for (std::size_t s = 0; s < model_.schemas.size(); ++s) {
        Schema& schema = model_.schemas[s];
        const std::size_t count = yyjson_arr_size(structArrays_[s]);
        // Sized once: struct addresses are registered below and must stay stable.
        schema.structs.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            Struct& target = schema.structs[i];
            if (auto resolved = resolveStruct(target, yyjson_arr_get(structArrays_[s], i), schema);
                !resolved) {
                return resolved;
            }
            if (!model_.structs.emplace(target.name, &target).second) {
                return fail(schema.source, "duplicate struct " + target.name);
            }
        }
    }
    return {};
}

} // namespace

Result<Model> loadModel(const std::filesystem::path& root,
                        const std::vector<std::filesystem::path>& files) {
    Loader loader(root);
    for (const std::filesystem::path& file : files) {
        if (auto parsed = loader.parse(file); !parsed) {
            return std::unexpected(parsed.error());
        }
    }
    if (auto resolved = loader.resolve(); !resolved) {
        return std::unexpected(resolved.error());
    }
    return loader.take();
}

} // namespace kagami::schemac

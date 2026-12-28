// SPDX-License-Identifier: Apache-2.0
// tools/schemac layout rules (docs/data_model.md §1, RFC 0001 §4.4): explicit interior and tail
// padding, declared strides, and rejection of malformed schemas.

#include "model.hpp"
#include "scratch_dir.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>

namespace {

namespace fs = std::filesystem;
namespace schemac = kagami::schemac;
using kagami::reflect::FieldKind;

/// Writes `structs` (a JSON array body) into a one-file schema in a scratch directory.
kagami::Result<schemac::Model> load(std::string_view structs, std::string_view extra = {}) {
    const kagami::test::ScratchDir scratch("schemac-test");
    const fs::path& root = scratch.path();
    std::ofstream(root / "test.json", std::ios::trunc)
        << R"({"module": "test", "name": "test", "namespace": "kagami::test", )" << extra
        << R"("outputs": {"cpp": "test.hpp"}, "structs": [)" << structs << "]}";
    return schemac::loadModel(root, {"test.json"});
}

const schemac::Struct& only(const schemac::Model& model) {
    REQUIRE(model.schemas.size() == 1);
    REQUIRE(model.schemas[0].structs.size() == 1);
    return model.schemas[0].structs[0];
}

} // namespace

TEST_CASE("an 8-byte-aligned struct gets an explicit tail padding field") {
    const auto model = load(R"({"name": "Params", "gpu": true, "fields": [
        {"name": "frame", "type": "address"}, {"name": "slot", "type": "uint32"}]})");
    REQUIRE(model.has_value());
    const schemac::Struct& params = only(*model);
    CHECK(params.size == 16);
    CHECK(params.alignment == 8);
    REQUIRE(params.fields.size() == 3);
    CHECK(params.fields[2].name == "padding");
    CHECK((params.fields[2].kind == FieldKind::Padding));
    CHECK(params.fields[2].offset == 12);
    const std::string cpp = schemac::emitCpp(model->schemas[0]);
    CHECK(cpp.find("static_assert(sizeof(Params) == 16 && alignof(Params) == 8);") !=
          std::string::npos);
    CHECK(cpp.find("static_assert(offsetof(Params, padding) == 12);") != std::string::npos);
}

TEST_CASE("interior alignment gaps and declared strides become numbered padding fields") {
    const auto model = load(R"({"name": "Record", "gpu": true, "stride": 32, "fields": [
        {"name": "count", "type": "uint32"}, {"name": "data", "type": "address"},
        {"name": "value", "type": "float"}]})");
    REQUIRE(model.has_value());
    const schemac::Struct& record = only(*model);
    CHECK(record.size == 32);
    REQUIRE(record.fields.size() == 5);
    CHECK(record.fields[1].name == "padding0");
    CHECK(record.fields[1].offset == 4);
    CHECK(record.fields[2].offset == 8);
    CHECK(record.fields[4].name == "padding1");
    CHECK(record.fields[4].size == 12);
    CHECK(record.fields[4].count == 3);
    const std::string slang = schemac::emitSlang(model->schemas[0]);
    CHECK(slang.find("uint padding1[3];") != std::string::npos);
}

TEST_CASE("CPU components get defaults, serializers and a registry entry") {
    const auto model = load(
        R"({"name": "Spin", "component": true, "fields": [
            {"name": "axis", "type": "float3", "default": [0, 1, 0]},
            {"name": "speed", "type": "float", "default": 0.5}]})",
        R"("cpp_includes": ["kagami/core/math.hpp"], )");
    REQUIRE(model.has_value());
    const std::string cpp = schemac::emitCpp(model->schemas[0]);
    CHECK(cpp.find("Vec3 axis{Vec3{0.0F, 1.0F, 0.0F}};") != std::string::npos);
    CHECK(cpp.find("float speed{0.5F};") != std::string::npos);
    CHECK(cpp.find("out.f32(value.axis.x); out.f32(value.axis.y); out.f32(value.axis.z);") !=
          std::string::npos);
    CHECK(cpp.find("inline constexpr std::uint32_t kComponentId<Spin> = 0;") != std::string::npos);
}

TEST_CASE("malformed schemas are rejected with the offending name") {
    const auto expectError = [](std::string_view structs, std::string_view needle) {
        const auto model = load(structs);
        REQUIRE_FALSE(model.has_value());
        INFO(model.error().message);
        CHECK(model.error().message.find(needle) != std::string::npos);
    };
    expectError(R"({"name": "A", "gpu": true, "fields": [{"name": "x", "type": "double"}]})",
                "not allowed in a GPU struct");
    expectError(R"({"name": "A", "fields": [{"name": "x", "type": "Missing"}]})",
                "unknown type Missing");
    expectError(R"({"name": "A", "stride": 6, "fields": [{"name": "x", "type": "float2"}]})",
                "stride 6");
    expectError(R"({"name": "A", "fields": [{"name": "x", "type": "float", "dflt": 1}]})",
                "unknown key 'dflt'");
    expectError(
        R"({"name": "A", "gpu": true, "fields": [{"name": "x", "type": "float", "default": 1}]})",
        "GPU structs take no defaults");
    expectError(R"({"name": "A", "doc": 42, "fields": [{"name": "x", "type": "float"}]})",
                "struct A: doc must be a string or an array of strings");
    expectError(R"({"name": "A", "doc": ["ok", 42], "fields": [{"name": "x", "type": "float"}]})",
                "struct A: doc must be a string or an array of strings");

    // Non-numeric, negative or out-of-range numeric fields are rejected instead of coercing to 0.
    const auto expectExtraError = [](std::string_view structs, std::string_view extra,
                                     std::string_view needle) {
        const auto model = load(structs, extra);
        REQUIRE_FALSE(model.has_value());
        INFO(model.error().message);
        CHECK(model.error().message.find(needle) != std::string::npos);
    };
    expectExtraError(R"({"name": "A", "fields": [{"name": "x", "type": "uint32"}]})",
                     R"("version": -1, )", "version");
    expectExtraError(R"({"name": "A", "fields": [{"name": "x", "type": "uint32"}]})",
                     R"("constants": [{"name": "kBad", "type": "uint32", "bit": -1}], )", "kBad");
    expectExtraError(R"({"name": "A", "fields": [{"name": "x", "type": "uint32"}]})",
                     R"("constants": [{"name": "kBad", "type": "uint32", "bit": 32}], )",
                     "bit must be < 32");
    expectExtraError(R"({"name": "A", "fields": [{"name": "x", "type": "uint32"}]})",
                     R"("constants": [{"name": "kBad", "type": "uint32", "value": -1}], )", "kBad");
    expectExtraError(R"({"name": "A", "fields": [{"name": "x", "type": "uint32"}]})",
                     R"("constants": [{"name": "kBad", "type": "uint32", "value": "1"}], )",
                     "kBad");
    expectExtraError(
        R"({"name": "A", "fields": [{"name": "x", "type": "uint32"}]})",
        R"("constants": [{"name": "kBad", "type": "int32", "value": 18446744073709551615}], )",
        "int32 range");
    expectExtraError(R"({"name": "A", "fields": [{"name": "x", "type": "uint32"}]})",
                     R"("constants": [{"name": "kBad", "type": "float", "value": "1.0"}], )",
                     "kBad");
    expectError(R"({"name": "A", "stride": -4, "fields": [{"name": "x", "type": "uint32"}]})",
                "stride");
    expectError(R"({"name": "A", "fields": [{"name": "x", "type": "uint32", "count": -1}]})",
                "count");
    expectError(R"({"name": "A", "fields": [{"name": "x", "type": "uint32", "default": -1}]})",
                "x default");
    expectError(R"({"name": "A", "fields": [{"name": "x", "type": "int32", "default": "1"}]})",
                "x default");
    expectError(R"({"name": "A", "fields": [{"name": "x", "type": "float", "default": "1"}]})",
                "x default");
    expectError(
        R"({"name": "A", "fields": [{"name": "x", "type": "float3", "default": [1, "2", 3]}]})",
        "x default");
}

TEST_CASE("hints for the editor go into the reflection, and broken ones are rejected") {
    const auto withField = [](const std::string& field) {
        return load(
            R"({"name": "Lamp", "component": true, "fields": [
            {"name": "kind", "type": "Kind"}, {"name": "x", )" +
                field + "}]}",
            R"("enums": [{"name": "Kind", "values": [{"name": "Point"}, {"name": "Spot"}]}], )");
    };
    const auto model = withField(
        R"("type": "float", "use": "radians", "min": 0, "max": "pi", "when": {"kind": ["Spot"]})");
    REQUIRE(model.has_value());
    CHECK(schemac::emitCpp(model->schemas[0])
              .contains(".hints = {.use = reflect::FieldUse::Radians, .least = 0.0, .most = "
                        "std::numbers::pi, .whenField = 0, .whenValues = 2}"));
    for (const auto& [field, needle] :
         {std::pair{R"("type": "float", "use": "angle")", "unknown use"},
          {R"("type": "float", "min": "tau")", "x min"},
          {R"("type": "float", "asset": "Model")", "names an asset"},
          {R"("type": "float", "when": {"other": ["Spot"]})", "one enum field"},
          {R"("type": "float", "when": {"kind": ["Rect"]})", "unknown value"},
          {R"("type": "float", "when": {"kind": []})", "names no value"}}) {
        const auto refused = withField(field);
        REQUIRE_FALSE(refused.has_value());
        INFO(refused.error().message);
        CHECK(refused.error().message.contains(needle));
    }
}

TEST_CASE("struct doc accepts either a string or an array of lines") {
    const auto model =
        load(R"({"name": "Body", "component": true, "doc": ["First line", "second line."], )"
             R"("fields": [{"name": "mass", "type": "float"}]})");
    REQUIRE(model.has_value());
    CHECK(only(*model).doc == "First line\nsecond line.");

    const std::string cpp = schemac::emitCpp(model->schemas[0]);
    CHECK(cpp.find("/// First line\n/// second line.\nstruct Body {") != std::string::npos);

    const std::string json = schemac::emitJsonSchema(model->schemas[0]);
    CHECK(json.find("\"description\": \"First line second line.\"") != std::string::npos);

    const std::string mcp = schemac::emitMcpSchemas(model->schemas[0]);
    CHECK(mcp.find("\"description\":\"First line second line.\"") != std::string::npos);
}

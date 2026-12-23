// SPDX-License-Identifier: Apache-2.0
// Toon material data (RFC 0003 §3.1): the VRMC_materials_mtoon import and the meta overrides.

#include "cook_toon.hpp"
#include "cooker_fixtures.hpp"
#include "ingest_gltf.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/manifest.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kagami;
using namespace kagami::test;
using runtime::cooked::ToonMaterial;
using runtime::cooked::ToonModel;

constexpr std::string_view kMToonUsed = R"("extensionsUsed":["VRMC_materials_mtoon"],)";

/// A named material whose VRMC_materials_mtoon extension holds `mtoon` (its members).
[[nodiscard]] std::string mtoonMaterial(std::string_view mtoon) {
    return std::format(R"({{"name":"Body","extensions":{{"VRMC_materials_mtoon":)"
                       R"({{"specVersion":"1.0"{}}}}}}})",
                       mtoon.empty() ? "" : std::format(",{}", mtoon));
}

} // namespace

TEST_CASE("glTF ingest imports VRMC_materials_mtoon into the Generic toon model") {
    const Guid model = deriveGuid(Guid{}, "toon");
    const std::string material = mtoonMaterial(
        R"("shadeColorFactor":[0.2,0.3,0.4],"shadingShiftFactor":-0.2,)"
        R"("shadingToonyFactor":0.95,"giEqualizationFactor":0.5,)"
        R"("parametricRimColorFactor":[1,0.5,0],"rimLightingMixFactor":0.25,)"
        R"("parametricRimFresnelPowerFactor":3,"parametricRimLiftFactor":0.1,)"
        R"("shadeMultiplyTexture":{"index":0},"shadingShiftTexture":{"index":0,"scale":0.5},)"
        R"("matcapFactor":[1,1,1],"outlineWidthMode":"none")");
    auto ingested = cooker::ingestGltf(
        triangleGlb(material, kMToonUsed, std::array<std::uint32_t, 3>{0, 1, 2}, pngOf(4)), model);
    REQUIRE(ingested.has_value());
    CHECK(ingested->materialNames == std::vector<std::string>{"Body"});
    REQUIRE(ingested->toon.size() == 1);
    const ToonMaterial& toon = ingested->toon.front();
    CHECK(toon.material == 0);
    CHECK(toon.model == ToonModel::Generic);
    CHECK(toon.shadeColor.z == doctest::Approx(0.4F));
    CHECK(toon.shadingShift == doctest::Approx(-0.2F));
    CHECK(toon.shadingToony == doctest::Approx(0.95F));
    CHECK(toon.shadingShiftTextureScale == doctest::Approx(0.5F));
    CHECK(toon.giEqualization == doctest::Approx(0.5F));
    CHECK(toon.rimColor.y == doctest::Approx(0.5F));
    CHECK(toon.rimLightingMix == doctest::Approx(0.25F));
    CHECK(toon.rimFresnelPower == doctest::Approx(3.0F));
    CHECK(toon.rimLift == doctest::Approx(0.1F));
    CHECK(toon.specularStrength == 0.0F); // MToon has no specular term.
    // The shade multiplier is color data, the shading shift a linear channel of the same image.
    CHECK(toon.shadeMultiplyTexture == deriveGuid(model, "image/0/srgb"));
    CHECK(toon.shadingShiftTexture == deriveGuid(model, "image/0/linear"));
    CHECK(toon.rimMultiplyTexture.isNull());
    CHECK(ingested->images.size() == 2);

    // Absent members take the MToon defaults.
    auto plain = cooker::ingestGltf(triangleGlb(mtoonMaterial({}), kMToonUsed), model);
    REQUIRE(plain.has_value());
    REQUIRE(plain->toon.size() == 1);
    CHECK(plain->toon.front().shadingToony == doctest::Approx(0.9F));
    CHECK(plain->toon.front().rimFresnelPower == doctest::Approx(5.0F));
    // A material without the extension has no toon record.
    auto physical = cooker::ingestGltf(triangleGlb(), model);
    REQUIRE(physical.has_value());
    CHECK(physical->toon.empty());
}

TEST_CASE("malformed MToon extensions fail the ingest") {
    const Guid model = deriveGuid(Guid{}, "toon-bad");
    for (const std::string_view bad :
         {R"("shadingToonyFactor":2)", R"("shadingShiftFactor":-1.5)",
          R"("parametricRimFresnelPowerFactor":-1)", R"("shadeColorFactor":[1,1])",
          R"("shadeMultiplyTexture":{"index":5})", R"("shadeMultiplyTexture":{"index":0.5})",
          R"("shadeMultiplyTexture":{"index":0,"texCoord":1})", R"("shadingTony":0.5)"}) {
        CAPTURE(bad);
        CHECK_FALSE(cooker::ingestGltf(triangleGlb(mtoonMaterial(bad), kMToonUsed,
                                                   std::array<std::uint32_t, 3>{0, 1, 2}, pngOf(4)),
                                       model)
                        .has_value());
    }
}

TEST_CASE("meta overrides set toon parameters per glTF material name") {
    const std::vector<std::string> names{"Skin", "", "Hair"};
    const auto apply = [&](std::string_view overrides, std::vector<ToonMaterial>& toon) {
        auto doc = json::read(overrides);
        REQUIRE(doc.has_value());
        return cooker::applyToonOverrides(yyjson_doc_get_root(doc->get()), names, toon);
    };
    // An imported record keeps the members the override does not name; a new one is inserted
    // in material order with the Generic defaults.
    std::vector<ToonMaterial> toon{ToonMaterial{.material = 2, .rimLift = 0.3F}};
    const Guid mask = deriveGuid(Guid{}, "mask");
    REQUIRE(apply(std::format(R"({{"Hair": {{"shadeColor": [0.5, 0.4, 0.3]}},
                                  "Skin": {{"model": "generic", "shadowMaskTexture": "{}"}}}})",
                              toString(mask)),
                  toon)
                .has_value());
    REQUIRE(toon.size() == 2);
    CHECK(toon[0].material == 0);
    CHECK(toon[0].shadowMaskTexture == mask);
    CHECK(toon[0].shadingToony == doctest::Approx(0.9F));
    CHECK(toon[1].material == 2);
    CHECK(toon[1].shadeColor.x == doctest::Approx(0.5F));
    CHECK(toon[1].rimLift == doctest::Approx(0.3F));
    CHECK(toon[1].model == ToonModel::Generic);

    // The Face and Hair models with their own members.
    REQUIRE(apply(std::format(R"({{"Hair": {{"model": "hair", "primaryColor": [1, 0.9, 0.8],
                                            "primaryExponent": 300, "secondaryShift": -0.2,
                                            "highlightShiftTexture": "{0}", "outlineWidth": 1.5,
                                            "outlineColor": [0.3, 0.2, 0.1], "depthRimWidth": 6,
                                            "depthRimColor": [1, 0.8, 0.6]}},
                                  "Skin": {{"model": "face", "faceTexture": "{0}",
                                            "shadowStrength": 0.5, "specularStrength": 2,
                                            "specularToony": 0.75, "throughHair": 0.4}}}})",
                              toString(mask)),
                  toon)
                .has_value());
    CHECK(toon[0].model == ToonModel::Face);
    CHECK(toon[0].faceTexture == mask);
    CHECK(toon[0].shadowStrength == doctest::Approx(0.5F));
    CHECK(toon[0].specularStrength == doctest::Approx(2.0F));
    CHECK(toon[0].specularToony == doctest::Approx(0.75F));
    CHECK(toon[1].specularStrength == doctest::Approx(1.0F));
    CHECK(toon[1].model == ToonModel::Hair);
    CHECK(toon[1].primaryColor.y == doctest::Approx(0.9F));
    CHECK(toon[1].primaryExponent == doctest::Approx(300.0F));
    CHECK(toon[1].secondaryShift == doctest::Approx(-0.2F));
    CHECK(toon[1].highlightShiftTexture == mask);
    CHECK(toon[1].outlineWidth == doctest::Approx(1.5F));
    CHECK(toon[1].outlineColor.y == doctest::Approx(0.2F));
    CHECK(toon[1].depthRimWidth == doctest::Approx(6.0F));
    CHECK(toon[1].depthRimColor.z == doctest::Approx(0.6F));
    CHECK(toon[0].throughHair == doctest::Approx(0.4F));
    CHECK(toon[1].throughHair == 0.0F);
    CHECK(toon[0].outlineWidth == 0.0F);
    CHECK(toon[0].depthRimWidth == 0.0F);

    for (const std::string_view bad :
         {R"({"Face": {}})", R"({"": {}})", R"({"Skin": {"shadingToony": 1.5}})",
          R"({"Skin": {"shadeColour": [1, 1, 1]}})", R"({"Skin": {"model": "face"}})",
          R"({"Skin": {"model": "eye"}})", R"({"Skin": {"shadowStrength": 1.5}})",
          R"({"Skin": {"model": "hair", "primaryExponent": 0}})",
          R"({"Skin": {"specularStrength": -1}})", R"({"Skin": {"specularToony": 1.5}})",
          R"({"Skin": {"outlineWidth": 5}})", R"({"Skin": {"throughHair": 1.5}})",
          R"({"Skin": {"depthRimWidth": -1}})", R"({"Skin": {"shadowMaskTexture": "not-a-guid"}})",
          R"(["Skin"])"}) {
        CAPTURE(bad);
        std::vector<ToonMaterial> scratch;
        CHECK_FALSE(apply(bad, scratch).has_value());
    }
    // Two materials of one name are ambiguous.
    const std::vector<std::string> twins{"Cloth", "Cloth"};
    auto doc = json::read(R"({"Cloth": {}})");
    REQUIRE(doc.has_value());
    std::vector<ToonMaterial> scratch;
    CHECK_FALSE(
        cooker::applyToonOverrides(yyjson_doc_get_root(doc->get()), twins, scratch).has_value());
}

TEST_CASE("a cooked model carries its toon records and depends on their textures") {
    const ScratchDir root("cooker-toon");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    const Guid model = deriveGuid(Guid{}, "toon-model");
    const Guid mask = deriveGuid(Guid{}, "toon-mask");
    std::filesystem::create_directories(source);
    REQUIRE(platform::writeFileAtomic(source / "mask.png", pngOf(4)).has_value());
    writeText(source / "mask.png.meta.json",
              std::format(R"({{"guid": "{}", "role": "data"}})", toString(mask)));
    REQUIRE(platform::writeFileAtomic(
                source / "avatar.vrm",
                triangleGlb(mtoonMaterial(R"("shadingShiftFactor":0.25)"), kMToonUsed))
                .has_value());
    writeText(source / "avatar.vrm.meta.json",
              std::format(R"({{"guid": "{}", "toon": {{"Body": {{"shadowMaskTexture": "{}"}}}}}})",
                          toString(model), toString(mask)));
    const cooker::CookStats stats = cook(source, out);
    CHECK(stats.failed == 0);
    CHECK(stats.misses == 2);

    const runtime::CookedModel cooked = cookedModel(out, model);
    REQUIRE(cooked.toon.size() == 1);
    CHECK(cooked.toon.front().shadingShift == doctest::Approx(0.25F)); // Imported.
    CHECK(cooked.toon.front().shadowMaskTexture == mask);              // Overridden.
    const runtime::Manifest manifest = readManifestAt(out);
    const runtime::cooked::ManifestEntry* entry = manifest.find(model);
    REQUIRE(entry != nullptr);
    CHECK(std::ranges::count(manifest.dependenciesOf(*entry), mask) == 1);

    // "toon" belongs to glTF metas only, and an override naming no material fails the model.
    writeText(source / "mask.png.meta.json",
              std::format(R"({{"guid": "{}", "role": "data", "toon": {{}}}})", toString(mask)));
    writeText(source / "avatar.vrm.meta.json",
              std::format(R"({{"guid": "{}", "toon": {{"Bdy": {{}}}}}})", toString(model)));
    CHECK(cook(source, out).failed == 2);
}

TEST_CASE("the .kmodel reader rejects toon records out of range or order") {
    runtime::CookedModel model{
        .boundsMin = {}, .boundsMax = {}, .materials = {{}, {}}, .parts = {}, .toon = {}};
    model.parts.push_back({.mesh = deriveGuid(Guid{}, "mesh"), .material = 0});
    model.toon = {ToonMaterial{.material = 0}, ToonMaterial{.material = 1}};
    const auto read = [&] {
        return runtime::readCookedModel(runtime::writeCookedModel(model)).has_value();
    };
    CHECK(read());
    model.toon = {ToonMaterial{.material = 1}, ToonMaterial{.material = 0}};
    CHECK_FALSE(read());
    model.toon = {ToonMaterial{.material = 2}};
    CHECK_FALSE(read());
    model.toon = {ToonMaterial{.material = 0, .giEqualization = -0.5F}};
    CHECK_FALSE(read());
}

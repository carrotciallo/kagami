// SPDX-License-Identifier: Apache-2.0
// Standalone material assets (ED5, F8), scene groups & prefabs with overrides (ED4, F6), and
// SimulationLibrary hot-reload (ED2/ED3, F7).

#include "cook_material.hpp"
#include "cook_procmesh.hpp"
#include "cooker.hpp"
#include "cooker_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/manifest.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/simulation_library.hpp>
#include <kagami/runtime/tsnc.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kagami;
using namespace kagami::test;

[[nodiscard]] runtime::Registry cookedScene(const std::filesystem::path& out, const Guid& guid) {
    auto scene = runtime::readCookedScene(artifactOf(out, guid));
    REQUIRE(scene.has_value());
    return std::move(*scene);
}

} // namespace

TEST_CASE("standalone .material.json cooks PBR, textures, and toon with procMaterial parity") {
    constexpr std::string_view kSharedPbr = R"({
        "baseColor": [0.8, 0.4, 0.2, 0.9],
        "emissive": [1.5, 0.5, 0.0],
        "metallic": 0.25,
        "roughness": 0.6,
        "doubleSided": 1,
        "ior": 1.45,
        "specular": 0.8,
        "specularColor": [0.9, 0.85, 0.8],
        "transmission": 0.1,
        "thickness": 0.05,
        "attenuationDistance": 2.0,
        "attenuationColor": [0.5, 0.8, 0.6],
        "dispersion": 0.4,
        "clearcoat": 0.7,
        "clearcoatRoughness": 0.15,
        "sheenColor": [0.2, 0.3, 0.4],
        "sheenRoughness": 0.5,
        "anisotropyStrength": 0.3,
        "anisotropyRotation": 0.75,
        "iridescence": 0.4,
        "iridescenceIor": 1.35,
        "iridescenceThicknessMin": 120.0,
        "iridescenceThicknessMax": 380.0,
        "diffuseTransmission": 0.2,
        "diffuseTransmissionColor": [0.7, 0.6, 0.5],
        "subsurfaceRadius": [0.02, 0.01, 0.005],
        "waveSlope": 0.1,
        "waveLength": 1.5,
        "acoustic": "wood"
    })";
    auto doc = json::read(kSharedPbr);
    REQUIRE(doc.has_value());
    const auto proc = cooker::procMaterial(yyjson_doc_get_root(doc->get()));
    const auto standalone = cooker::parseMaterialAsset(yyjson_doc_get_root(doc->get()));
    REQUIRE(proc.has_value());
    REQUIRE(standalone.has_value());
    CHECK_FALSE(standalone->toon.has_value());
    CHECK(runtime::writeCookedMaterial({.material = *proc}) ==
          runtime::writeCookedMaterial(*standalone));

    // Full cook with textures + toon block + MaterialOverride in a scene.
    const ScratchDir root("cooker-material");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    std::filesystem::create_directories(source);

    const Guid albedoGuid = deriveGuid(Guid{}, "mat-albedo");
    const Guid normalGuid = deriveGuid(Guid{}, "mat-normal");
    const Guid maskGuid = deriveGuid(Guid{}, "mat-mask");
    const Guid matGuid = deriveGuid(Guid{}, "mat-hero");
    const Guid sceneGuid = deriveGuid(Guid{}, "mat-scene");

    REQUIRE(platform::writeFileAtomic(source / "albedo.png", pngOf(4)).has_value());
    writeText(source / "albedo.png.meta.json",
              std::format(R"({{"guid": "{}", "role": "color"}})", toString(albedoGuid)));
    REQUIRE(platform::writeFileAtomic(source / "normal.png", pngOf(4)).has_value());
    writeText(source / "normal.png.meta.json",
              std::format(R"({{"guid": "{}", "role": "data"}})", toString(normalGuid)));
    REQUIRE(platform::writeFileAtomic(source / "mask.png", pngOf(4)).has_value());
    writeText(source / "mask.png.meta.json",
              std::format(R"({{"guid": "{}", "role": "data"}})", toString(maskGuid)));

    writeText(source / "hero.material.json",
              std::format(R"({{
                  "baseColor": [0.9, 0.7, 0.5, 1.0],
                  "metallic": 0.1,
                  "roughness": 0.4,
                  "normalScale": 1.25,
                  "alphaMode": "mask",
                  "alphaCutoff": 0.35,
                  "doubleSided": true,
                  "baseColorTexture": "{}",
                  "normalTexture": "{}",
                  "toon": {{
                      "model": "generic",
                      "shadeColor": [0.3, 0.2, 0.2],
                      "shadingShift": -0.1,
                      "shadowMaskTexture": "{}"
                  }}
              }})",
                          toString(albedoGuid), toString(normalGuid), toString(maskGuid)));
    writeText(source / "hero.material.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(matGuid)));

    writeText(source / "stage.scene.json", std::format(R"({{
                  "schema_version": {},
                  "entities": [{{
                      "id": 1,
                      "components": {{
                          "Transform": {{}},
                          "MaterialOverride": {{"material": "{}", "part": 0}}
                      }}
                  }}]
              }})",
                                                       runtime::kSchemaVersion, toString(matGuid)));
    writeText(source / "stage.scene.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(sceneGuid)));

    const cooker::CookStats stats = cook(source, out);
    CHECK(stats.failed == 0);
    CHECK(stats.misses == 5);

    const runtime::Manifest manifest = readManifestAt(out);
    const runtime::cooked::ManifestEntry* matEntry = manifest.find(matGuid);
    REQUIRE(matEntry != nullptr);
    CHECK(matEntry->type == runtime::cooked::AssetType::Material);
    CHECK(runtime::Manifest::pathOf(*matEntry).ends_with(".kmat"));

    const auto matDeps = manifest.dependenciesOf(*matEntry);
    CHECK(matDeps.size() == 3);
    CHECK(std::ranges::contains(matDeps, albedoGuid));
    CHECK(std::ranges::contains(matDeps, normalGuid));
    CHECK(std::ranges::contains(matDeps, maskGuid));

    const auto cookedMat = runtime::readCookedMaterial(artifactOf(out, matGuid));
    REQUIRE(cookedMat.has_value());
    CHECK(cookedMat->material.baseColorFactor.x == doctest::Approx(0.9F));
    CHECK(cookedMat->material.normalScale == doctest::Approx(1.25F));
    CHECK(cookedMat->material.alphaMode == runtime::cooked::AlphaMode::Mask);
    CHECK(cookedMat->material.alphaCutoff == doctest::Approx(0.35F));
    CHECK(cookedMat->material.doubleSided == 1U);
    CHECK(cookedMat->material.baseColor == albedoGuid);
    CHECK(cookedMat->material.normal == normalGuid);
    REQUIRE(cookedMat->toon.has_value());
    CHECK(cookedMat->toon->model == runtime::cooked::ToonModel::Generic);
    CHECK(cookedMat->toon->shadingShift == doctest::Approx(-0.1F));
    CHECK(cookedMat->toon->shadowMaskTexture == maskGuid);
    CHECK(runtime::writeCookedMaterial(*cookedMat) == artifactOf(out, matGuid));

    const runtime::cooked::ManifestEntry* sceneEntry = manifest.find(sceneGuid);
    REQUIRE(sceneEntry != nullptr);
    CHECK(std::ranges::contains(manifest.dependenciesOf(*sceneEntry), matGuid));
    const runtime::Registry scene = cookedScene(out, sceneGuid);
    const auto* overrideMat = scene.get<runtime::MaterialOverride>(scene.entityAt(0));
    REQUIRE(overrideMat != nullptr);
    CHECK(overrideMat->material == matGuid);
    CHECK(overrideMat->part == 0U);
    CHECK(runtime::assetsOf(scene, scene.entityAt(0)) == std::vector{matGuid});

    // Reject malformed material JSONs.
    for (const std::string_view bad :
         {R"({"unknownKey": 1})", R"({"roughness": 2.0})", R"({"alphaMode": "translucent"})",
          R"({"doubleSided": "yes"})", R"({"baseColorTexture": "not-a-guid"})",
          R"({"toon": {"model": "face"}})"}) {
        CAPTURE(bad);
        auto badDoc = json::read(bad);
        REQUIRE(badDoc.has_value());
        CHECK_FALSE(cooker::parseMaterialAsset(yyjson_doc_get_root(badDoc->get())).has_value());
    }
}

TEST_CASE("scenes with groups and prefabs expand with overrides and transitive recook") {
    // Scenes without groups/prefabs produce byte-identical cooked output.
    const std::string plainScene = std::format(R"({{
        "schema_version": {},
        "entities": [
            {{"id": 1, "components": {{"Name": {{"value": "solo"}},
                                      "Transform": {{"position": [1, 2, 3]}}}}}}
        ]
    }})",
                                               runtime::kSchemaVersion);
    const auto plainDefault = runtime::parseSceneJson(plainScene);
    const auto plainWithResolver = runtime::parseSceneJson(
        plainScene, [](const Guid&) -> Result<std::string> { return std::string{}; });
    REQUIRE(plainDefault.has_value());
    REQUIRE(plainWithResolver.has_value());
    CHECK(runtime::writeCookedScene(*plainDefault) ==
          runtime::writeCookedScene(*plainWithResolver));

    const ScratchDir root("cooker-prefabs");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    std::filesystem::create_directories(source);

    const Guid matGuid = deriveGuid(Guid{}, "prefab-mat");
    const Guid innerGuid = deriveGuid(Guid{}, "prefab-inner");
    const Guid outerGuid = deriveGuid(Guid{}, "prefab-outer");
    const Guid levelGuid = deriveGuid(Guid{}, "prefab-level");

    writeText(source / "gold.material.json",
              R"({"baseColor": [1.0, 0.85, 0.2, 1.0], "metallic": 1.0, "roughness": 0.2})");
    writeText(source / "gold.material.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(matGuid)));

    const auto innerJson = [](float intensity) {
        return std::format(R"({{
            "schema_version": {},
            "entities": [
                {{"id": 1, "components": {{
                    "Name": {{"value": "lamp"}},
                    "Transform": {{"position": [1, 0, 0]}},
                    "Light": {{"kind": "Spot", "intensity": {}}}
                }}}},
                {{"id": 2, "components": {{
                    "Name": {{"value": "hinge"}},
                    "Joint": {{"a": 1, "b": 0, "anchorB": [0, 1, 0]}}
                }}}}
            ]
        }})",
                           runtime::kSchemaVersion, intensity);
    };
    writeText(source / "inner.scene.json", innerJson(100.0F));
    writeText(source / "inner.scene.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(innerGuid)));

    writeText(source / "outer.scene.json",
              std::format(R"({{
                  "schema_version": {},
                  "entities": [
                      {{"id": 1, "components": {{
                          "Name": {{"value": "pedestal"}},
                          "Transform": {{"position": [0, 2, 0]}}
                      }}}}
                  ],
                  "prefabs": [
                      {{"id": 10, "name": "top_lamp", "prefab": "{}", "position": [2, 0, 0]}}
                  ]
              }})",
                          runtime::kSchemaVersion, toString(innerGuid)));
    writeText(source / "outer.scene.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(outerGuid)));

    writeText(source / "level.scene.json",
              std::format(R"({{
                  "schema_version": {},
                  "groups": [
                      {{"id": 1, "name": "props", "members": [1]}},
                      {{"id": 2, "name": "lamps", "parent": 1, "members": [20]}}
                  ],
                  "entities": [
                      {{"id": 1, "components": {{
                          "Name": {{"value": "floor"}},
                          "Transform": {{"position": [0, 0, 0]}}
                      }}}}
                  ],
                  "prefabs": [
                      {{
                          "id": 20,
                          "name": "hero_pedestal",
                          "prefab": "{}",
                          "position": [10, 0, 0],
                          "scale": [2, 2, 2],
                          "group": 2,
                          "overrides": {{
                              "1": {{
                                  "Name": {{"value": "custom_pedestal"}},
                                  "MaterialOverride": {{"material": "{}"}}
                              }}
                          }}
                      }}
                  ]
              }})",
                          runtime::kSchemaVersion, toString(outerGuid), toString(matGuid)));
    writeText(source / "level.scene.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(levelGuid)));

    const cooker::CookStats first = cook(source, out);
    CHECK(first.failed == 0);
    CHECK(first.misses == 4);

    // Check manifest dependencies include both transitive prefabs and overridden material.
    const runtime::Manifest manifest = readManifestAt(out);
    const runtime::cooked::ManifestEntry* levelEntry = manifest.find(levelGuid);
    REQUIRE(levelEntry != nullptr);
    const auto deps = manifest.dependenciesOf(*levelEntry);
    CHECK(std::ranges::contains(deps, outerGuid));
    CHECK(std::ranges::contains(deps, innerGuid));
    CHECK(std::ranges::contains(deps, matGuid));

    // Check expanded entities, transforms, entity remapping and overrides.
    const runtime::Registry level = cookedScene(out, levelGuid);
    REQUIRE(level.size() == 4); // floor + pedestal + lamp + hinge
    const runtime::Entity floor = level.entityAt(0);
    const runtime::Entity pedestal = level.entityAt(1);
    const runtime::Entity lamp = level.entityAt(2);
    const runtime::Entity hinge = level.entityAt(3);

    CHECK(runtime::textOf(level.get<runtime::Name>(floor)->value) == "floor");
    CHECK(runtime::textOf(level.get<runtime::Name>(pedestal)->value) == "custom_pedestal");
    CHECK(level.get<runtime::Transform>(pedestal)->position.x == doctest::Approx(10.0));
    CHECK(level.get<runtime::Transform>(pedestal)->position.y == doctest::Approx(4.0));
    CHECK(level.get<runtime::Transform>(pedestal)->scale.x == doctest::Approx(2.0F));
    REQUIRE(level.get<runtime::MaterialOverride>(pedestal) != nullptr);
    CHECK(level.get<runtime::MaterialOverride>(pedestal)->material == matGuid);
    CHECK(level.get<runtime::MaterialOverride>(pedestal)->part == 0xFFFFFFFFU);

    // Lamp was at [1,0,0] in inner, shifted by [2,0,0] in outer -> [3,0,0], then scaled by 2
    // and shifted by [10,0,0] in level -> [16,0,0].
    CHECK(runtime::textOf(level.get<runtime::Name>(lamp)->value) == "lamp");
    CHECK(level.get<runtime::Transform>(lamp)->position.x == doctest::Approx(16.0));
    CHECK(level.get<runtime::Light>(lamp)->intensity == doctest::Approx(100.0F));
    // Joint.a must be remapped to the expanded lamp entity.
    CHECK(level.get<runtime::Joint>(hinge)->a == lamp);
    CHECK(level.get<runtime::Joint>(hinge)->anchorB.y == doctest::Approx(2.0));

    // Second cook without changes is 100% cache hit.
    const cooker::CookStats cached = cook(source, out);
    CHECK(cached.failed == 0);
    CHECK(cached.misses == 0);
    CHECK(cached.hits == 4);

    // Modifying inner.scene.json transitively re-cooks inner, outer AND level while preserving
    // overrides.
    writeText(source / "inner.scene.json", innerJson(250.0F));
    const cooker::CookStats recooked = cook(source, out);
    CHECK(recooked.failed == 0);
    CHECK(recooked.misses == 3); // inner, outer, level; gold.material.json is a hit.
    CHECK(recooked.hits == 1);

    const runtime::Registry updatedLevel = cookedScene(out, levelGuid);
    REQUIRE(updatedLevel.size() == 4);
    CHECK(updatedLevel.get<runtime::Light>(updatedLevel.entityAt(2))->intensity ==
          doctest::Approx(250.0F));
    CHECK(runtime::textOf(updatedLevel.get<runtime::Name>(updatedLevel.entityAt(1))->value) ==
          "custom_pedestal");
}

TEST_CASE("prefab expansion detects cycles, enforces max depth 8, and validates groups") {
    const Guid a = deriveGuid(Guid{}, "cycle-a");
    const Guid b = deriveGuid(Guid{}, "cycle-b");
    const std::map<Guid, std::string> cycleMap{
        {a, std::format(R"({{"schema_version": {}, "entities": [],
                            "prefabs": [{{"id": 1, "prefab": "{}"}}]}})",
                        runtime::kSchemaVersion, toString(b))},
        {b, std::format(R"({{"schema_version": {}, "entities": [],
                            "prefabs": [{{"id": 1, "prefab": "{}"}}]}})",
                        runtime::kSchemaVersion, toString(a))}};
    const runtime::PrefabResolver cycleResolver = [&](const Guid& g) -> Result<std::string> {
        const auto it = cycleMap.find(g);
        if (it == cycleMap.end()) {
            return makeError(ErrorCode::NotFound, "missing");
        }
        return it->second;
    };
    const auto cycle = runtime::parseSceneJson(cycleMap.at(a), cycleResolver);
    REQUIRE_FALSE(cycle.has_value());
    CHECK(cycle.error().message.contains("cycle"));

    // Depth 8 succeeds; depth 9 fails.
    std::map<Guid, std::string> chain;
    std::vector<Guid> ids;
    for (int i = 0; i <= 9; ++i) {
        ids.push_back(deriveGuid(Guid{}, std::format("depth-{}", i)));
    }
    chain[ids[9]] = std::format(R"({{"schema_version": {}, "entities": [{{"id": 1,
                                    "components": {{"Transform": {{}}}}}}]}})",
                                runtime::kSchemaVersion);
    for (std::size_t i = 9; i-- > 0;) {
        chain[ids[i]] = std::format(
            R"({{"schema_version": {}, "entities": [], "prefabs": [{{"id": 1, "prefab": "{}"}}]}})",
            runtime::kSchemaVersion, toString(ids[i + 1]));
    }
    const runtime::PrefabResolver chainResolver = [&](const Guid& g) -> Result<std::string> {
        return chain.at(g);
    };
    // Root at ids[1] -> ids[2]..ids[9] = 8 nested levels: succeeds.
    CHECK(runtime::parseSceneJson(chain.at(ids[1]), chainResolver).has_value());
    // Root at ids[0] -> ids[1]..ids[9] = 9 nested levels: fails.
    const auto tooDeep = runtime::parseSceneJson(chain.at(ids[0]), chainResolver);
    REQUIRE_FALSE(tooDeep.has_value());
    CHECK(tooDeep.error().message.contains("depth"));

    // Group validation rejects unknown keys and parent cycles.
    CHECK_FALSE(runtime::parseSceneJson(std::format(R"({{"schema_version": {}, "entities": [],
        "groups": [{{"id": 1, "name": "g", "bogus": 1}}]}})",
                                                    runtime::kSchemaVersion))
                    .has_value());
    CHECK_FALSE(runtime::parseSceneJson(std::format(R"({{"schema_version": {}, "entities": [],
        "groups": [{{"id": 1, "parent": 2}}, {{"id": 2, "parent": 1}}]}})",
                                                    runtime::kSchemaVersion))
                    .has_value());
}

TEST_CASE("SimulationLibrary::reload picks up re-cooked scripts and prefabs") {
    const ScratchDir root("sim-reload");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    std::filesystem::create_directories(source);

    const Guid scriptGuid = deriveGuid(Guid{}, "reload-script");
    const Guid prefabGuid = deriveGuid(Guid{}, "reload-prefab");

    const std::string scriptV1 = "function tick(e, dt) end\n";
    const std::string scriptV2 = "function tick(e, dt) local x = 42 end\n";
    const auto prefabJson = [&](double x) {
        return std::format(R"({{
            "schema_version": {},
            "entities": [{{
                "id": 1,
                "components": {{
                    "Transform": {{"position": [{}, 0, 0]}},
                    "Script": {{"name": "{}"}}
                }}
            }}]
        }})",
                           runtime::kSchemaVersion, x, toString(scriptGuid));
    };

    writeText(source / "logic.luau", scriptV1);
    writeText(source / "logic.luau.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(scriptGuid)));
    writeText(source / "crate.scene.json", prefabJson(1.0));
    writeText(source / "crate.scene.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(prefabGuid)));

    REQUIRE(cook(source, out).failed == 0);

    auto sim = runtime::SimulationLibrary::open(out);
    REQUIRE(sim.has_value());
    const auto s1 = sim->script(scriptGuid);
    const auto p1 = sim->prefab(prefabGuid);
    REQUIRE(s1.has_value());
    REQUIRE(p1.has_value());
    CHECK(**s1 == scriptV1);
    CHECK((*p1)->get<runtime::Transform>((*p1)->entityAt(0))->position.x == doctest::Approx(1.0));

    // No changes -> reload returns 0.
    const auto unchanged = sim->reload();
    REQUIRE(unchanged.has_value());
    CHECK(*unchanged == 0U);

    // Edit both script and prefab, re-cook, and reload.
    writeText(source / "logic.luau", scriptV2);
    writeText(source / "crate.scene.json", prefabJson(7.5));
    REQUIRE(cook(source, out).failed == 0);

    const auto reloaded = sim->reload();
    REQUIRE(reloaded.has_value());
    CHECK(*reloaded == 2U);

    const auto s2 = sim->script(scriptGuid);
    const auto p2 = sim->prefab(prefabGuid);
    REQUIRE(s2.has_value());
    REQUIRE(p2.has_value());
    CHECK(**s2 == scriptV2);
    CHECK((*p2)->get<runtime::Transform>((*p2)->entityAt(0))->position.x == doctest::Approx(7.5));

    // AssetLibrary::assetHash reports the manifest content hash.
    auto assets = runtime::AssetLibrary::open(out);
    REQUIRE(assets.has_value());
    const auto scriptHash = assets->assetHash(scriptGuid);
    REQUIRE(scriptHash.has_value());
    if (scriptHash.has_value()) {
        CHECK(*scriptHash == sim->contentHash(scriptGuid));
    }
    CHECK_FALSE(assets->assetHash(deriveGuid(Guid{}, "missing")).has_value());
}

TEST_CASE("cooker cooks .ktsnc assets and binds them from .material.json") {
    const ScratchDir root("cooker-tsnc-material");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    std::filesystem::create_directories(source);

    const Guid tsncGuid = deriveGuid(Guid{}, "tsnc-pbr-set");
    const Guid matGuid = deriveGuid(Guid{}, "tsnc-pbr-mat");

    runtime::TsncTextureSet set{.width = 16, .height = 16, .channelCount = 9};
    runtime::TsncLatentPlane plane{.width = 16, .height = 16};
    plane.bc1Bytes.assign(runtime::tsncPlaneBytes(16, 16), std::byte{0x3CU});
    set.latents.push_back(plane);
    set.maps = {
        {.channelOffset = 0, .channelCount = 3, .srgb = true},
        {.channelOffset = 3, .channelCount = 3, .srgb = false, .reconstructNormalZ = true},
        {.channelOffset = 6, .channelCount = 3, .srgb = false},
    };
    const auto tsncBytes = runtime::writeTsnc(set);
    REQUIRE(tsncBytes.has_value());
    REQUIRE(platform::writeFileAtomic(source / "brick.ktsnc", *tsncBytes).has_value());
    writeText(source / "brick.ktsnc.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(tsncGuid)));

    writeText(source / "brick.material.json", std::format(R"({{
                  "baseColor": [1.0, 1.0, 1.0, 1.0],
                  "metallic": 1.0,
                  "roughness": 1.0,
                  "neuralTextureSet": "{}",
                  "neuralMaps": ["baseColor", "normal", "metalRough"]
              }})",
                                                          toString(tsncGuid)));
    writeText(source / "brick.material.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(matGuid)));

    const cooker::CookStats stats = cook(source, out);
    CHECK(stats.failed == 0);
    CHECK(stats.misses == 2);

    const runtime::Manifest manifest = readManifestAt(out);
    const runtime::cooked::ManifestEntry* tsncEntry = manifest.find(tsncGuid);
    REQUIRE(tsncEntry != nullptr);
    CHECK(tsncEntry->type == runtime::cooked::AssetType::NeuralTextureSet);
    CHECK(runtime::Manifest::pathOf(*tsncEntry).ends_with(".ktsnc"));

    const runtime::cooked::ManifestEntry* matEntry = manifest.find(matGuid);
    REQUIRE(matEntry != nullptr);
    CHECK(matEntry->type == runtime::cooked::AssetType::Material);
    const auto deps = manifest.dependenciesOf(*matEntry);
    CHECK(deps.size() == 1);
    CHECK(std::ranges::contains(deps, tsncGuid));

    const auto cookedMat = runtime::readCookedMaterial(artifactOf(out, matGuid));
    REQUIRE(cookedMat.has_value());
    CHECK(cookedMat->material.neuralTextureSet == tsncGuid);
    CHECK(cookedMat->material.neuralMapSlots[0] == runtime::cooked::kNeuralSlotBaseColor);
    CHECK(cookedMat->material.neuralMapSlots[1] == runtime::cooked::kNeuralSlotNormal);
    CHECK(cookedMat->material.neuralMapSlots[2] == runtime::cooked::kNeuralSlotMetalRough);
    CHECK(cookedMat->material.neuralMapSlots[3] == runtime::cooked::kNeuralSlotNone);

    // Reject invalid neuralMaps declarations.
    const auto parseJsonMat = [](std::string_view text) {
        auto doc = json::read(text);
        REQUIRE(doc.has_value());
        return cooker::parseMaterialAsset(yyjson_doc_get_root(doc->get()));
    };
    CHECK_FALSE(parseJsonMat(R"({"neuralMaps": ["baseColor"]})").has_value());
    CHECK_FALSE(parseJsonMat(std::format(R"({{"neuralTextureSet": "{}"}})", toString(tsncGuid)))
                    .has_value());
    CHECK_FALSE(
        parseJsonMat(
            std::format(R"({{"neuralTextureSet": "{}", "neuralMaps": ["baseColor", "baseColor"]}})",
                        toString(tsncGuid)))
            .has_value());
    CHECK_FALSE(
        parseJsonMat(
            std::format(
                R"({{"baseColorTexture": "{}", "neuralTextureSet": "{}", "neuralMaps": ["baseColor"]}})",
                toString(deriveGuid(Guid{}, "tex")), toString(tsncGuid)))
            .has_value());
}

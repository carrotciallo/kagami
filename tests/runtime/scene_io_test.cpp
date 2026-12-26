// SPDX-License-Identifier: Apache-2.0
// Scene formats (docs/data_model.md §3): v1 -> v2 migration, JSON and cooked round trips, and
// path-qualified rejection of malformed source scenes.

#include <kagami/core/guid.hpp>
#include <kagami/core/reflection.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <limits>
#include <ostream>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace runtime = kagami::runtime;
using runtime::Registry;

namespace {

/// A Mirror-0 era (schema v1) scene: flat entity members, camera/environment at top level.
constexpr std::string_view kV1Scene = R"({
  "schema_version": 1,
  "camera": {"position": [0, 1.6, 4], "rotation": [0, 0, 0, 1], "vertical_fov": 0.9, "ev100": 3},
  "environment": [0.5, 0.6, 0.7],
  "entities": [
    {"id": 7, "name": "sun", "transform": {"rotation": [-0.5, 0, 0, 0.8660254]},
     "light": {"type": "directional", "intensity": 1000, "color": [1, 0.9, 0.8]}},
    {"id": 9, "name": "helmet", "asset": "DamagedHelmet",
     "transform": {"position": [1, 0, -2], "scale": [2, 2, 2]},
     "spin": {"axis": [0, 1, 0], "radians_per_second": 0.5}},
    {"id": 11, "name": "lamp", "light": {"type": "spot", "intensity": 200, "outer_cone": 0.6}}
  ]
})";

std::string name(const Registry& registry, runtime::Entity entity) {
    return registry.get<runtime::Name>(entity)->value.data();
}

std::string errorOf(std::string_view json) {
    const auto parsed = runtime::parseSceneJson(json);
    REQUIRE_FALSE(parsed.has_value());
    return parsed.error().message;
}

} // namespace

TEST_CASE("v1 scenes migrate to v3 components and resources") {
    const auto migrated = runtime::migrateSceneJson(kV1Scene);
    REQUIRE(migrated.has_value());
    CHECK(migrated->find(std::format("\"schema_version\": {}", runtime::kSchemaVersion)) !=
          std::string::npos);

    const auto parsed = runtime::parseSceneJson(kV1Scene);
    REQUIRE(parsed.has_value());
    const Registry& registry = *parsed;
    REQUIRE(registry.size() == 3);
    std::vector<runtime::Entity> entities;
    std::ranges::copy(registry.entities(), std::back_inserter(entities));
    CHECK(name(registry, entities[0]) == "sun");
    CHECK(registry.get<runtime::Light>(entities[0])->kind == runtime::LightKind::Directional);
    CHECK(registry.get<runtime::Light>(entities[0])->color.y == doctest::Approx(0.9F));
    CHECK(registry.get<runtime::Transform>(entities[0])->scale.x == 1.0F); // schema default

    CHECK(name(registry, entities[1]) == "helmet");
    CHECK(registry.get<runtime::Model>(entities[1])->asset ==
          kagami::deriveGuid(kagami::Guid{}, "DamagedHelmet"));
    CHECK(registry.get<runtime::Transform>(entities[1])->position.z == -2.0);
    CHECK(registry.get<runtime::Spin>(entities[1])->radiansPerSecond == 0.5F);
    CHECK(registry.get<runtime::Light>(entities[1]) == nullptr);

    const auto* lamp = registry.get<runtime::Light>(entities[2]);
    REQUIRE(lamp != nullptr);
    CHECK(lamp->kind == runtime::LightKind::Spot);
    CHECK(lamp->outerCone == 0.6F);

    CHECK(registry.resource<runtime::Camera>().verticalFov == 0.9F);
    CHECK(registry.resource<runtime::Camera>().position.y == 1.6);
    CHECK(registry.resource<runtime::Environment>().radiance.z == 0.7F);
}

TEST_CASE("source and cooked scenes round-trip to the same state hash") {
    const auto parsed = runtime::parseSceneJson(kV1Scene);
    REQUIRE(parsed.has_value());
    const std::uint64_t hash = parsed->stateHash();

    const std::string json = runtime::writeSceneJson(*parsed);
    const auto reparsed = runtime::parseSceneJson(json);
    REQUIRE(reparsed.has_value());
    CHECK(reparsed->stateHash() == hash);
    CHECK(runtime::writeSceneJson(*reparsed) == json); // canonical writer is a fixed point

    const std::vector<std::byte> cooked = runtime::writeCookedScene(*parsed);
    const auto loaded = runtime::readCookedScene(cooked);
    REQUIRE(loaded.has_value());
    CHECK(loaded->stateHash() == hash);
    CHECK(runtime::writeCookedScene(*loaded) == cooked);

    // Cooked scenes keep exact handles, including generations and the free list.
    Registry edited = *loaded;
    edited.destroy(*std::ranges::next(edited.entities().begin()));
    (void)edited.create(runtime::componentMask<runtime::Transform>());
    const auto restored = runtime::readCookedScene(runtime::writeCookedScene(edited));
    REQUIRE(restored.has_value());
    CHECK(restored->stateHash() == edited.stateHash());
}

TEST_CASE("v2 scenes migrate to v18; spot radius, sun disks and the atmosphere round-trip") {
    constexpr std::string_view kV2Scene = R"({"schema_version": 2, "entities": [{"id": 1,
        "components": {"Light": {"kind": "Spot", "intensity": 100}}}]})";
    const auto migrated = runtime::migrateSceneJson(kV2Scene);
    REQUIRE(migrated.has_value());
    CHECK(migrated->find(std::format("\"schema_version\": {}", runtime::kSchemaVersion)) !=
          std::string::npos);
    const auto parsed = runtime::parseSceneJson(kV2Scene);
    REQUIRE(parsed.has_value());
    const runtime::Entity entity = *parsed->entities().begin();
    REQUIRE(parsed->get<runtime::Light>(entity) != nullptr);
    CHECK(parsed->get<runtime::Light>(entity)->radius == 0.0F);
    CHECK(parsed->get<runtime::Light>(entity)->camera == runtime::CameraVisibility::Visible);

    const auto sphere = runtime::parseSceneJson(R"({"schema_version": 3, "entities": [{"id": 1,
        "components": {"Light": {"kind": "Spot", "intensity": 100, "radius": 0.25}}}]})");
    REQUIRE(sphere.has_value());
    CHECK(sphere->get<runtime::Light>(*sphere->entities().begin())->radius == 0.25F);

    const auto sky = runtime::parseSceneJson(R"({"schema_version": 4,
        "resources": {"Environment": {"mode": "Atmosphere"}},
        "entities": [{"id": 1, "components": {"Light": {"kind": "Sun", "intensity": 1e5,
                                                        "angularRadius": 0.004654}}}]})");
    REQUIRE(sky.has_value());
    const auto* sun = sky->get<runtime::Light>(*sky->entities().begin());
    REQUIRE(sun != nullptr);
    CHECK(sun->kind == runtime::LightKind::Sun);
    CHECK(sun->angularRadius == 0.004654F);
    CHECK(sky->resource<runtime::Environment>().mode == runtime::EnvironmentMode::Atmosphere);
    CHECK(sky->resource<runtime::Fog>().density == 0.0F);
}

TEST_CASE("a scene holds at most one Sun light at every ingestion boundary") {
    const auto twoSuns = runtime::parseSceneJson(R"({"schema_version": 8, "entities": [
        {"id": 1, "components": {"Light": {"kind": "Sun"}}},
        {"id": 2, "components": {"Light": {"kind": "Sun"}}}]})");
    REQUIRE_FALSE(twoSuns.has_value());
    CHECK(twoSuns.error().message.contains("one Sun"));

    // Cooked bytes are not validated on read; World::create is the runtime boundary.
    runtime::Registry registry;
    for (int i = 0; i < 2; ++i) {
        const runtime::Entity e = registry.create(runtime::componentMask<runtime::Light>());
        registry.get<runtime::Light>(e)->kind = runtime::LightKind::Sun;
    }
    const auto cooked = runtime::readCookedScene(runtime::writeCookedScene(registry));
    REQUIRE(cooked.has_value());
    const auto world = runtime::World::create(*cooked);
    REQUIRE_FALSE(world.has_value());
    CHECK(world.error().message.contains("one Sun"));

    registry.get<runtime::Light>(*registry.entities().begin())->kind = runtime::LightKind::Spot;
    CHECK(runtime::World::create(registry).has_value());
}

TEST_CASE("Animator: scene defaults, limits, and no interpolation into the first tick") {
    const auto scene = [](std::string_view animator) {
        return runtime::parseSceneJson(std::format(
            R"({{"schema_version": 17, "entities": [{{"id": 1, "components": {{"Animator": {}}}}}]}})",
            animator));
    };
    const auto parsed = scene(R"({"clip": "run", "time": 1.5, "playback": "Once"})");
    REQUIRE(parsed.has_value());
    const auto world = runtime::World::create(*parsed);
    REQUIRE(world.has_value());
    const auto* animator =
        world->registry().get<runtime::Animator>(*world->registry().entities().begin());
    REQUIRE(animator != nullptr);
    CHECK(std::string_view(animator->clip.data()) == "run");
    CHECK(animator->time == 1.5);
    CHECK(animator->previousTime == 1.5);
    CHECK(animator->speed == 1.0F);
    CHECK(animator->playback == runtime::Playback::Once);
    CHECK_FALSE(scene(R"({"speed": 101})").has_value());
}

TEST_CASE("Light response: physical by default, ToonKey on any kind but Rect") {
    const auto scene = [](std::string_view light) {
        return runtime::parseSceneJson(std::format(
            R"({{"schema_version": 16, "entities": [{{"id": 1, "components": {{"Light": {}}}}}]}})",
            light));
    };
    const auto physical = scene("{}");
    REQUIRE(physical.has_value());
    CHECK(physical->get<runtime::Light>(*physical->entities().begin())->response ==
          runtime::LightResponse::Physical);
    const auto key = scene(R"({"kind": "Spot", "response": "ToonKey"})");
    REQUIRE(key.has_value());
    const auto cooked = runtime::readCookedScene(runtime::writeCookedScene(*key));
    REQUIRE(cooked.has_value());
    CHECK(cooked->get<runtime::Light>(*cooked->entities().begin())->response ==
          runtime::LightResponse::ToonKey);
    const auto rect = scene(R"({"kind": "Rect", "response": "ToonKey"})");
    REQUIRE_FALSE(rect.has_value());
    CHECK(rect.error().message.contains("ToonKey"));
}

TEST_CASE("scene ingestion applies the spawn rules to every component") {
    const auto parsed = runtime::parseSceneJson(R"({"schema_version": 8, "resources": {},
        "entities": [{"id": 1, "components": {"Transform": {}}},
                     {"id": 2, "components": {"Transform": {},
                                              "ParticleEmitter": {"lifetime": 0}}}]})");
    REQUIRE_FALSE(parsed.has_value());
    CHECK(parsed.error().message.contains("entities[1].components"));
    CHECK(parsed.error().message.contains("ParticleEmitter"));

    runtime::Registry registry;
    const runtime::Entity e =
        registry.create(runtime::componentMask<runtime::Transform, runtime::ParticleEmitter>());
    registry.get<runtime::ParticleEmitter>(e)->lifetime = 0.0F;
    const auto cooked = runtime::readCookedScene(runtime::writeCookedScene(registry));
    REQUIRE(cooked.has_value());
    const auto world = runtime::World::create(*cooked);
    REQUIRE_FALSE(world.has_value());
    CHECK(world.error().message.contains("ParticleEmitter"));
    const auto restored = runtime::World::create(runtime::Snapshot{.registry = registry});
    REQUIRE_FALSE(restored.has_value());
    CHECK(restored.error().message.contains("ParticleEmitter"));
}

TEST_CASE("every ingestion boundary rejects a degenerate Transform") {
    const auto parsed = runtime::parseSceneJson(R"({"schema_version": 8, "resources": {},
        "entities": [{"id": 1, "components": {"Transform": {"scale": [0, 1, 1]}}}]})");
    REQUIRE_FALSE(parsed.has_value());
    CHECK(parsed.error().message.contains("entities[0].components"));
    CHECK(parsed.error().message.contains("Transform"));

    // No physics body: only the shared validation sees it.
    runtime::Registry registry;
    const runtime::Entity e = registry.create(runtime::componentMask<runtime::Transform>());
    registry.get<runtime::Transform>(e)->rotation = kagami::Quat{0.0F, 0.0F, 0.0F, 2.0F};
    CHECK_FALSE(runtime::World::create(runtime::Snapshot{.registry = registry}).has_value());
    CHECK_FALSE(runtime::World::create(registry).has_value());
}

TEST_CASE("v7 Fog resource round-trips and out-of-range fog is rejected") {
    const auto foggy = runtime::parseSceneJson(R"({"schema_version": 7, "resources": {"Fog":
        {"density": 0.05, "heightFalloff": 0.2, "albedo": [0.9, 0.8, 0.7], "g": 0.6}},
        "entities": []})");
    REQUIRE(foggy.has_value());
    const auto& fog = foggy->resource<runtime::Fog>();
    CHECK(fog.density == 0.05F);
    CHECK(fog.heightFalloff == 0.2F);
    CHECK(fog.albedo.z == 0.7F);
    CHECK(fog.g == 0.6F);
    const auto again = runtime::parseSceneJson(runtime::writeSceneJson(*foggy));
    REQUIRE(again.has_value());
    CHECK(again->stateHash() == foggy->stateHash());

    for (const std::string_view bad : {R"({"density": -1})", R"({"heightFalloff": -0.1})",
                                       R"({"albedo": [1.5, 0, 0]})", R"({"g": 1})"}) {
        CAPTURE(bad);
        CHECK(errorOf(std::format(R"({{"schema_version": 7, "resources": {{"Fog": {}}},
                                    "entities": []}})",
                                  bad))
                  .find("resources.Fog") != std::string::npos);
    }
}

TEST_CASE("v8 Camera lens fields default off, round-trip, and reject out-of-range values") {
    const auto plain = runtime::parseSceneJson(R"({"schema_version": 7, "entities": []})");
    REQUIRE(plain.has_value());
    const auto& defaults = plain->resource<runtime::Camera>();
    CHECK(defaults.fNumber == 0.0F);
    CHECK(defaults.shutterAngle == 0.0F);

    const auto lens = runtime::parseSceneJson(R"({"schema_version": 8, "resources": {"Camera":
        {"focalLength": 0.035, "fNumber": 2.8, "focusDistance": 4, "shutterAngle": 3.14159,
         "bladeCount": 7, "tiltShift": [0.1, -0.05]}}, "entities": []})");
    REQUIRE(lens.has_value());
    const auto& camera = lens->resource<runtime::Camera>();
    CHECK(camera.focalLength == 0.035F);
    CHECK(camera.fNumber == 2.8F);
    CHECK(camera.bladeCount == 7);
    CHECK(camera.tiltShift.y == -0.05F);
    const auto again = runtime::parseSceneJson(runtime::writeSceneJson(*lens));
    REQUIRE(again.has_value());
    CHECK(again->stateHash() == lens->stateHash());
    // A pinhole has no focus to be in reach of the lens.
    CHECK(runtime::parseSceneJson(R"({"schema_version": 8, "resources": {"Camera":
        {"focalLength": 0.1, "focusDistance": 0.05}}, "entities": []})")
              .has_value());

    for (const std::string_view bad :
         {R"({"focalLength": 0})", R"({"fNumber": 0.2})", R"({"focusDistance": -1})",
          R"({"focalLength": 0.1, "focusDistance": 0.1, "fNumber": 2})", R"({"shutterAngle": 7})",
          R"({"bladeCount": 2})", R"({"tiltShift": [1.6, 0]})", R"({"verticalFov": 0})",
          R"({"rotation": [0, 0, 0, 0]})"}) {
        CAPTURE(bad);
        CHECK(errorOf(std::format(R"({{"schema_version": 8, "resources": {{"Camera": {}}},
                                    "entities": []}})",
                                  bad))
                  .find("resources.Camera") != std::string::npos);
    }
}

TEST_CASE("v9 Decal components round-trip and reject out-of-range values and a 65th decal") {
    const auto scene = runtime::parseSceneJson(R"({"schema_version": 9, "entities": [{"id": 1,
        "components": {"Transform": {"scale": [0.5, 0.5, 0.2]},
                       "Decal": {"color": [0.8, 0.1, 0.1], "opacity": 0.7, "angleFade": 0.6}}}]})");
    REQUIRE(scene.has_value());
    const auto* decal = scene->get<runtime::Decal>(scene->entityAt(0));
    REQUIRE(decal != nullptr);
    CHECK(decal->opacity == 0.7F);
    CHECK(decal->roughness == 0.5F);
    CHECK(decal->texture.isNull());
    const auto again = runtime::parseSceneJson(runtime::writeSceneJson(*scene));
    REQUIRE(again.has_value());
    CHECK(again->stateHash() == scene->stateHash());

    for (const std::string_view bad : {R"({"opacity": 1.5})", R"({"color": [2, 0, 0]})",
                                       R"({"roughness": -0.1})", R"({"angleFade": 2})"}) {
        CAPTURE(bad);
        CHECK(errorOf(std::format(R"({{"schema_version": 9, "entities": [{{"id": 1,
                                    "components": {{"Decal": {}}}}}]}})",
                                  bad))
                  .find("Decal") != std::string::npos);
    }
    std::string many = R"({"schema_version": 9, "entities": [)";
    for (int i = 1; i <= 65; ++i) {
        many +=
            std::format(R"({}{{"id": {}, "components": {{"Decal": {{}}}}}})", i > 1 ? "," : "", i);
    }
    many += "]}";
    CHECK(errorOf(many).find("64 decals") != std::string::npos);
}

TEST_CASE("v28 Mirror components round-trip and reject what is no rectangle and a 17th mirror") {
    const auto scene = runtime::parseSceneJson(R"({"schema_version": 28, "entities": [{"id": 1,
        "components": {"Transform": {}, "Mirror": {"center": [0, 0.5, 0],
                       "halfU": [0, 0, 0.5], "halfV": [0.5, 0, 0]}}}]})");
    REQUIRE(scene.has_value());
    const auto* mirror = scene->get<runtime::Mirror>(scene->entityAt(0));
    REQUIRE(mirror != nullptr);
    CHECK(mirror->center.y == 0.5F);
    const auto again = runtime::parseSceneJson(runtime::writeSceneJson(*scene));
    REQUIRE(again.has_value());
    CHECK(again->stateHash() == scene->stateHash());

    for (const std::string_view bad : {R"({"halfU": [0, 0, 0]})", R"({"halfU": [0.5, 0.5, 0]})"}) {
        CAPTURE(bad);
        CHECK(errorOf(std::format(R"({{"schema_version": 28, "entities": [{{"id": 1,
                                    "components": {{"Mirror": {}}}}}]}})",
                                  bad))
                  .find("Mirror") != std::string::npos);
    }
    std::string many = R"({"schema_version": 28, "entities": [)";
    for (int i = 1; i <= 17; ++i) {
        many +=
            std::format(R"({}{{"id": {}, "components": {{"Mirror": {{}}}}}})", i > 1 ? "," : "", i);
    }
    many += "]}";
    CHECK(errorOf(many).find("16 mirrors") != std::string::npos);
}

TEST_CASE("v30 FogVolume components round-trip and reject out-of-range values and a 33rd volume") {
    const auto scene = runtime::parseSceneJson(R"({"schema_version": 30, "entities": [{"id": 1,
        "components": {"Transform": {"scale": [4, 1, 4]},
                       "FogVolume": {"shape": "Ellipsoid", "density": 0.3, "heightFalloff": 0.5,
                                     "albedo": [0.9, 0.8, 0.7], "g": 0.4}}}]})");
    REQUIRE(scene.has_value());
    const auto* volume = scene->get<runtime::FogVolume>(scene->entityAt(0));
    REQUIRE(volume != nullptr);
    CHECK(volume->shape == runtime::FogVolumeShape::Ellipsoid);
    CHECK(volume->density == 0.3F);
    CHECK(volume->albedo.z == 0.7F);
    const auto again = runtime::parseSceneJson(runtime::writeSceneJson(*scene));
    REQUIRE(again.has_value());
    CHECK(again->stateHash() == scene->stateHash());

    for (const std::string_view bad : {R"({"density": -1})", R"({"heightFalloff": -0.1})",
                                       R"({"albedo": [2, 0, 0]})", R"({"g": -1})"}) {
        CAPTURE(bad);
        CHECK(errorOf(std::format(R"({{"schema_version": 30, "entities": [{{"id": 1,
                                    "components": {{"FogVolume": {}}}}}]}})",
                                  bad))
                  .find("FogVolume") != std::string::npos);
    }
    std::string many = R"({"schema_version": 30, "entities": [)";
    for (int i = 1; i <= 33; ++i) {
        many += std::format(R"({}{{"id": {}, "components": {{"FogVolume": {{}}}}}})",
                            i > 1 ? "," : "", i);
    }
    many += "]}";
    CHECK(errorOf(many).find("32 fog volumes") != std::string::npos);
}

TEST_CASE("v31 Flurry components round-trip and reject out-of-range values") {
    const auto scene = runtime::parseSceneJson(R"({"schema_version": 31, "entities": [{"id": 1,
        "components": {"Transform": {"scale": [4, 3, 4]},
                       "Flurry": {"asset": "588744bb-f5c7-5ca4-b387-aa863f180899", "count": 60,
                                  "velocity": [0.4, -0.5, 0], "sway": 0.2, "swayPeriod": 2.5,
                                  "spin": 3, "scaleMin": 0.8, "scaleMax": 1.2, "seed": 9}}}]})");
    REQUIRE(scene.has_value());
    const auto* flurry = scene->get<runtime::Flurry>(scene->entityAt(0));
    REQUIRE(flurry != nullptr);
    CHECK(flurry->count == 60);
    CHECK(flurry->velocity.x == 0.4F);
    CHECK(runtime::assetsOf(*scene, scene->entityAt(0)) == std::vector{flurry->asset});
    const auto again = runtime::parseSceneJson(runtime::writeSceneJson(*scene));
    REQUIRE(again.has_value());
    CHECK(again->stateHash() == scene->stateHash());

    for (const std::string_view bad :
         {R"({"count": 1025})", R"({"sway": -1})", R"({"swayPeriod": 0})", R"({"scaleMin": 0})",
          R"({"scaleMin": 2, "scaleMax": 1})"}) {
        CAPTURE(bad);
        CHECK(errorOf(std::format(R"({{"schema_version": 31, "entities": [{{"id": 1,
                                    "components": {{"Flurry": {}}}}}]}})",
                                  bad))
                  .find("Flurry") != std::string::npos);
    }
}

TEST_CASE("v10 Light camera visibility round-trips and rejects unknown names") {
    const auto scene = runtime::parseSceneJson(R"({"schema_version": 10, "entities": [{"id": 1,
        "components": {"Light": {"kind": "Rect", "intensity": 10, "camera": "Hidden"}}}]})");
    REQUIRE(scene.has_value());
    const auto* light = scene->get<runtime::Light>(scene->entityAt(0));
    REQUIRE(light != nullptr);
    CHECK(light->camera == runtime::CameraVisibility::Hidden);
    const auto again = runtime::parseSceneJson(runtime::writeSceneJson(*scene));
    REQUIRE(again.has_value());
    CHECK(again->stateHash() == scene->stateHash());
    CHECK(errorOf(R"({"schema_version": 10, "entities": [{"id": 1,
        "components": {"Light": {"kind": "Rect", "camera": "Glossy"}}}]})")
              .find("camera") != std::string::npos);
}

TEST_CASE("camera paths read plain and grouped camera lists in order") {
    constexpr std::string_view kJson = R"({
        "walk": [{"position": [1, 2, 3]}, {"position": [4, 5, 6], "verticalFov": 0.5}],
        "spin": [[{"position": [1, 0, 0]}], [{"position": [2, 0, 0]}, {"position": [3, 0, 0]}]],
        "empty": [],
        "bad": [{"position": [1, 2, 3], "zoom": 2}]
    })";
    const auto walk = runtime::readCameraPath(kJson, "walk");
    REQUIRE(walk.has_value());
    REQUIRE(walk->size() == 2);
    CHECK(walk->at(1).position.y == 5.0);
    CHECK(walk->at(1).verticalFov == 0.5F);
    CHECK(walk->at(0).verticalFov == runtime::Camera{}.verticalFov);
    const auto spin = runtime::readCameraPath(kJson, "spin");
    REQUIRE(spin.has_value());
    REQUIRE(spin->size() == 3);
    CHECK(spin->at(2).position.x == 3.0);
    CHECK_FALSE(runtime::readCameraPath(kJson, "teleport").has_value());
    CHECK_FALSE(runtime::readCameraPath(kJson, "empty").has_value());
    const auto bad = runtime::readCameraPath(kJson, "bad");
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().message.find("bad[0].zoom") != std::string::npos);
}

TEST_CASE("signed integer fields reject values that would wrap") {
    static constexpr std::array<kagami::reflect::FieldInfo, 1> kFields{
        {{.name = "value", .kind = kagami::reflect::FieldKind::Int32, .size = 4}}};
    static constexpr kagami::reflect::TypeInfo kInfo{
        .name = "Signed", .size = 4, .alignment = 4, .fields = kFields};
    std::int32_t value = 0;
    const auto read = [&](std::string_view number) {
        return runtime::readStructJson(kInfo, std::format(R"({{"value": {}}})", number),
                                       std::as_writable_bytes(std::span(&value, 1)));
    };
    CHECK(read("2147483647").has_value());
    CHECK(value == 2147483647);
    CHECK(read("-2147483648").has_value());
    CHECK(value == std::numeric_limits<std::int32_t>::min());
    CHECK_FALSE(read("2147483648").has_value());
    CHECK_FALSE(read("-2147483649").has_value());
    CHECK_FALSE(read("18446744073709551615").has_value());
    CHECK_FALSE(read("1.0").has_value());
}

TEST_CASE("malformed scenes are rejected with the offending path") {
    CHECK(errorOf("{").find("JSON parse error") != std::string::npos);
    CHECK(errorOf(std::format(R"({{"schema_version": {}, "entities": []}})",
                              runtime::kSchemaVersion + 1))
              .find("schema_version") != std::string::npos);
    CHECK(errorOf(R"({"schema_version": 2, "entities": [{"id": 1, "components": {"Bogus": {}}}]})")
              .find("entities[0].components.Bogus") != std::string::npos);
    CHECK(errorOf(R"({"schema_version": 2, "entities": [{"id": 1, "components":
                    {"Transform": {"scale": [1, 2]}}}]})")
              .find("entities[0].components.Transform.scale") != std::string::npos);
    CHECK(errorOf(R"({"schema_version": 2, "entities": [{"id": 1, "components":
                    {"Light": {"kind": "Area"}}}]})")
              .find("LightKind") != std::string::npos);
    CHECK(
        errorOf(R"({"schema_version": 2, "entities": [{"id": 1}, {"id": 1}]})").find("duplicate") !=
        std::string::npos);
    CHECK(errorOf(R"({"schema_version": 29, "resources": {"Environment": {"mode": "Map"}},
                    "entities": []})")
              .find("resources.Environment") != std::string::npos);
    CHECK(errorOf(R"({"schema_version": 2, "entities": [], "extra": 0})").find("extra") !=
          std::string::npos);
    CHECK(errorOf(R"({"schema_version": 1, "entities": [{"id": 1, "light": {"type": "area"}}]})")
              .find("entities[0].light.type") != std::string::npos);

    const std::string longName(64, 'x');
    CHECK(errorOf(
              R"({"schema_version": 2, "entities": [{"id": 1, "components": {"Name": {"value": ")" +
              longName + R"("}}}]})")
              .find("at most 63") != std::string::npos);

    // String64 is NUL-padded and read back with strnlen, so an embedded NUL would silently
    // truncate the value instead of failing. Both String64 fields (Name::value, Script::name)
    // reject one at the scene boundary.
    CHECK(errorOf(R"({"schema_version": 2, "entities": [{"id": 1, "components":
                    {"Name": {"value": "a\u0000b"}}}]})")
              .find("without NUL") != std::string::npos);
    CHECK(errorOf(R"({"schema_version": 2, "entities": [{"id": 1, "components":
                    {"Script": {"name": "a\u0000b"}}}]})")
              .find("without NUL") != std::string::npos);

    // A rejected read leaves the destination untouched: the NUL is refused before any byte is
    // written into the fixed-size buffer, so a pre-filled Name keeps its contents.
    runtime::Name untouched{};
    untouched.value.front() = 'Z';
    runtime::Name before = untouched;
    const auto read =
        runtime::readStructJson(runtime::reflection::kNameInfo, R"({"value": "a\u0000b"})",
                                std::as_writable_bytes(std::span(&untouched, 1)));
    CHECK_FALSE(read.has_value());
    CHECK(untouched.value == before.value);

    const std::vector<std::byte> truncated(6, std::byte{0});
    CHECK_FALSE(runtime::readCookedScene(truncated).has_value());
}

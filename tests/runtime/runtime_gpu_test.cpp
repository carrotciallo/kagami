// SPDX-License-Identifier: Apache-2.0
// Mirror-0 room through the runtime: cooked assets, world simulation and the frame builder
// driving the renderer offscreen under validation.
#include "cooker_fixtures.hpp"
#include "ies_text.hpp"
#include "mirror0_assets.hpp"
#include "renderer_fixtures.hpp"
#include "restir_gate.hpp"
#include "rig_fixture.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/random.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <cooker.hpp>
#include <doctest/doctest.h>
#include <stb_image_write.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

using runtime::World;

constexpr platform::Extent kExtent{320, 180};
// Rounded up so every frame completes one tick (1/60 s is not a whole number of ns).
constexpr std::uint64_t kTickNs = (1'000'000'000ULL / World::kTicksPerSecond) + 1;

struct RoomFixture : RendererFixture {
    runtime::AssetLibrary assets;
    World world{value(World::create(loadMirror0(*renderer, assets)), "World::create")};
    runtime::FrameBuilder builder{value(runtime::FrameBuilder::create(*renderer), "FrameBuilder")};

    /// Advances the world by one frame of wall time and renders it.
    renderer::FrameReadback frame(renderer::Readback readbacks, std::uint64_t elapsed = kTickNs) {
        world.advance(elapsed);
        unwrap(device->beginFrame(), "beginFrame");
        const renderer::FrameDesc desc = value(builder.build(world, assets, *renderer), "build");
        unwrap(renderer->renderFrame(desc, {.extent = kExtent,
                                            .readbacks = readbacks,
                                            .pickPixel = {kExtent.width / 2, kExtent.height / 2}}),
               "renderFrame");
        return value(renderer->readback(), "readback");
    }
};

} // namespace

TEST_CASE("Mirror-0 room loads, simulates and renders with motion and picks" *
          doctest::test_suite("gpu-smoke")) {
    RoomFixture room;
    CHECK(room.assets.assets().size() == 6); // room, plinth, four sample models.
    CHECK(room.world.registry().size() == 11);

    renderer::FrameReadback last;
    for (int i = 0; i < 12; ++i) {
        last = room.frame(renderer::Readback::Radiance | renderer::Readback::Motion |
                          renderer::Readback::Pick);
    }
    CHECK(room.world.tickIndex() == 12);

    // Every pixel is lit and finite; the room is closed, so nothing samples the bare sky except
    // through the window.
    const std::size_t pixels = std::size_t{kExtent.width} * kExtent.height;
    REQUIRE(last.radiance.size() == pixels * 4);
    const bool finite =
        std::ranges::all_of(last.radiance, [](float v) { return std::isfinite(v); });
    CHECK(finite);

    // The spinning BoomBox produces motion; static geometry does not.
    const auto moving =
        std::ranges::count_if(std::views::iota(std::size_t{0}, pixels), [&last](std::size_t p) {
            return std::hypot(last.motion[p * 2], last.motion[(p * 2) + 1]) > 0.01F;
        });
    CHECK(moving > 0);
    CHECK(static_cast<std::size_t>(moving) < pixels / 10);

    REQUIRE(last.pick.has_value());
    const renderer::PickHit hit = last.pick.value_or(renderer::PickHit{});
    CHECK(hit.hit);
    CHECK(room.world.registry().entityAt(hit.entity).isValid());
}

TEST_CASE("Cooked meshes shared by dark and emissive models retain emitter geometry on demand") {
    const ScratchDir scratch("shared-emitter-mesh");
    const auto source = scratch.path() / "source";
    const auto out = scratch.path() / "out";
    std::filesystem::create_directories(source);
    const Guid lit = deriveGuid(Guid{}, "lit");
    const Guid dark = deriveGuid(Guid{}, "dark");
    const auto write = [](const std::filesystem::path& path, std::string_view text) {
        unwrap(platform::writeFileAtomic(path, std::as_bytes(std::span(text))), "write");
    };
    // Cook one single-page emitter mesh, then author another model using precisely that mesh.
    write(source / "panel.procmesh.json",
          R"({"shape":"panel","material":{"emissive":[10,10,10]}})");
    write(source / "panel.procmesh.json.meta.json",
          std::format(R"({{"guid":"{}"}})", toString(lit)));
    auto cooker = value(cooker::Cooker::open({.sourceRoot = source, .outDir = out}), "open");
    static_cast<void>(value(cooker.cookAll(), "cook"));
    runtime::Manifest manifest = value(
        runtime::readManifest(value(platform::readFile(out / "manifest.bin"), "read manifest")),
        "manifest");
    const auto litEntry = *manifest.find(lit);
    auto model = value(
        runtime::readCookedModel(value(
            runtime::readArtifact(out, litEntry, runtime::cooked::AssetType::Model), "read model")),
        "model");
    REQUIRE(model.materials.size() == 1);
    model.materials.front().emissive = {};
    const auto data = runtime::writeCookedModel(model);
    const Hash128 hash = hash128(data);
    auto darkEntry = litEntry;
    darkEntry.guid = dark;
    darkEntry.contentHash = {hash.high, hash.low};
    darkEntry.size = data.size();
    darkEntry.path.fill(0);
    constexpr std::string_view kPath = "dark.kmodel";
    std::ranges::copy(kPath, darkEntry.path.begin());
    unwrap(platform::writeFileAtomic(out / kPath, data), "write dark model");
    manifest.entries.push_back(darkEntry);
    std::ranges::sort(manifest.entries, {}, &runtime::cooked::ManifestEntry::guid);
    unwrap(platform::writeFileAtomic(out / "manifest.bin", runtime::writeManifest(manifest)),
           "write manifest");

    RendererFixture f;
    auto assets = value(runtime::AssetLibrary::open(out), "open assets");
    const auto d = value(assets.load(*f.renderer, dark), "load dark");
    const auto mesh = assets.at(d).parts.front().mesh;
    CHECK(f.renderer->emitterGeometryBytes(mesh) == 0);
    const auto l = value(assets.load(*f.renderer, lit), "load lit");
    const auto& part = assets.at(l).parts.front();
    REQUIRE(part.mesh == mesh);
    const auto retained = f.renderer->emitterGeometryBytes(mesh);
    CHECK(retained > 0);
    MESSAGE("same cooked mesh emitter geometry bytes: dark 0, promoted "
            << retained << ", first emissive frame releases it");
    const auto camera = cameraAt({0.0, 0.0, 3.0});
    const auto at = placeAt({});
    const std::array instances{renderer::InstanceDesc{
        .mesh = mesh, .material = part.material, .current = at, .previous = at}};
    static_cast<void>(f.render({.camera = camera,
                                .previousCamera = camera,
                                .instances = instances,
                                .accumulation = renderer::Accumulation::Mean},
                               {.extent = kExtent, .readbacks = renderer::Readback::Radiance}));
    CHECK(f.renderer->emitterGeometryBytes(mesh) == 0);
}

TEST_CASE("cooked models hot-reload at a frame boundary") {
    const kagami::test::ScratchDir scratch("hot-reload-test");
    const std::filesystem::path& root = scratch.path();
    const std::filesystem::path source = root / "source";
    const std::filesystem::path out = root / "out";
    const Guid box = deriveGuid(Guid{}, "hot-reload-box");
    const auto write = [&source](const std::string& name, const std::string& text) {
        std::filesystem::create_directories(source);
        unwrap(platform::writeFileAtomic(source / name,
                                         std::as_bytes(std::span(text.data(), text.size()))),
               "writeFileAtomic");
    };
    const auto cook = [&] {
        auto cooker = value(cooker::Cooker::open({.sourceRoot = source, .outDir = out}), "open");
        return value(cooker.cookAll(), "cookAll");
    };
    write("box.procmesh.json", R"({"shape": "box"})");
    write("box.procmesh.json.meta.json", std::format(R"({{"guid": "{}"}})", toString(box)));
    write("scene.scene.json",
          std::format(
              R"({{"schema_version": 2, "resources": {{"Camera": {{"position": [0, 0, 3]}}}},)"
              R"( "entities": [{{"id": 1, "components": {{"Transform": {{}}, )"
              R"("Model": {{"asset": "{}"}}}}}}]}})",
              toString(box)));
    write("scene.scene.json.meta.json",
          std::format(R"({{"guid": "{}"}})", toString(deriveGuid(Guid{}, "hot-reload-scene"))));
    CHECK(cook().misses == 2);

    RendererFixture fixture;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(out), "open");
    World world{value(World::create(value(assets.loadScene(*fixture.renderer,
                                                           deriveGuid(Guid{}, "hot-reload-scene")),
                                          "loadScene")),
                      "World::create")};
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*fixture.renderer), "FrameBuilder");
    const auto frame = [&] {
        unwrap(fixture.device->beginFrame(), "beginFrame");
        const renderer::FrameDesc desc =
            value(builder.build(world, assets, *fixture.renderer), "build");
        unwrap(fixture.renderer->renderFrame(
                   desc, {.extent = kExtent,
                          .readbacks = renderer::Readback::Pick,
                          .pickPixel = {kExtent.width / 2, kExtent.height / 2}}),
               "renderFrame");
        return value(fixture.renderer->readback(), "readback");
    };
    CHECK(frame().pick.value_or(renderer::PickHit{}).hit);
    CHECK(value(assets.reload(*fixture.renderer), "reload") == 0); // Nothing changed.

    const std::uint32_t index = assets.find(box).value_or(0);
    const renderer::MeshId before = assets.at(index).parts.front().mesh;
    write("box.procmesh.json", R"({"shape": "box", "min": [-1, -1, -1], "max": [1, 1, 1]})");
    const cooker::CookStats stats = cook();
    CHECK(stats.misses == 1);
    CHECK(stats.hits == 1);
    // The edit lands between two frames: the next frame draws the re-uploaded mesh.
    CHECK(value(assets.reload(*fixture.renderer), "reload") == 1);
    CHECK(assets.at(index).parts.front().mesh != before);
    CHECK(assets.at(index).boundsMax.x == doctest::Approx(1.0F));
    CHECK(frame().pick.value_or(renderer::PickHit{}).hit);
    CHECK(value(assets.reload(*fixture.renderer), "reload") == 0);
}

TEST_CASE("a cooked scene's IES profile, gobo and particle texture reach the frame") {
    const kagami::test::ScratchDir scratch("light-assets-test");
    const std::filesystem::path& root = scratch.path();
    const std::filesystem::path source = root / "source";
    const std::filesystem::path out = root / "out";
    const auto write = [&source](const std::string& name, std::span<const std::byte> bytes) {
        std::filesystem::create_directories(source);
        unwrap(platform::writeFileAtomic(source / name, bytes), "writeFileAtomic");
    };
    const auto writeText = [&write](const std::string& name, const std::string& text) {
        write(name, std::as_bytes(std::span(text.data(), text.size())));
    };
    const Guid profile = deriveGuid(Guid{}, "light-assets-profile");
    const Guid gobo = deriveGuid(Guid{}, "light-assets-gobo");
    const Guid scene = deriveGuid(Guid{}, "light-assets-scene");
    writeText("lamp.ies", iesFile(range(0.0, 90.0, 10.0), {0.0},
                                  [](double theta, double) { return 100.0 + theta; }));
    writeText("lamp.ies.meta.json", std::format(R"({{"guid": "{}"}})", toString(profile)));
    std::vector<std::byte> png;
    const std::array<std::uint8_t, 64> rgba{}; // 4 x 4 RGBA8.
    REQUIRE(stbi_write_png_to_func(
                [](void* context, void* data, int length) {
                    const std::span bytes(static_cast<const std::byte*>(data),
                                          static_cast<std::size_t>(length));
                    auto* sink = static_cast<std::vector<std::byte>*>(context);
                    sink->insert(sink->end(), bytes.begin(), bytes.end());
                },
                &png, 4, 4, 4, rgba.data(), 16) != 0);
    write("gobo.png", png);
    writeText("gobo.png.meta.json", std::format(R"({{"guid": "{}"}})", toString(gobo)));
    const Guid spark = deriveGuid(Guid{}, "light-assets-spark"); // Cooked, not in the scene.
    write("spark.png", png);
    writeText("spark.png.meta.json", std::format(R"({{"guid": "{}"}})", toString(spark)));
    writeText("scene.scene.json",
              std::format(R"({{"schema_version": 9, "resources": {{}}, "entities": [)"
                          R"({{"id": 1, "components": {{"Transform": {{}}, "Light": {{)"
                          R"("kind": "Spot", "intensity": 100, "outerCone": 0.5, )"
                          R"("ies": "{}", "gobo": "{}"}}}}}}, )"
                          R"({{"id": 2, "components": {{"Transform": {{}}, )"
                          R"("ParticleEmitter": {{"rate": 600, "texture": "{}"}}}}}}, )"
                          R"({{"id": 3, "components": {{"Transform": {{}}, )"
                          R"("Decal": {{"texture": "{}"}}}}}}]}})",
                          toString(profile), toString(gobo), toString(gobo), toString(gobo)));
    writeText("scene.scene.json.meta.json", std::format(R"({{"guid": "{}"}})", toString(scene)));
    auto cooker = value(cooker::Cooker::open({.sourceRoot = source, .outDir = out}), "open");
    CHECK(value(cooker.cookAll(), "cookAll").misses == 4);

    RendererFixture fixture;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(out), "open");
    World world{value(World::create(value(assets.loadScene(*fixture.renderer, scene), "loadScene")),
                      "World::create")};
    const runtime::LightProfileAsset* resident = assets.findLightProfile(profile);
    REQUIRE(resident != nullptr);
    CHECK(resident->peakCandela == doctest::Approx(190.0F));
    const std::optional<renderer::ImageId> goboImage = assets.findImage(gobo);
    REQUIRE(goboImage.has_value());
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*fixture.renderer), "FrameBuilder");
    unwrap(fixture.device->beginFrame(), "beginFrame");
    const renderer::FrameDesc desc =
        value(builder.build(world, assets, *fixture.renderer), "build");
    REQUIRE(desc.lights.size() == 1);
    CHECK(desc.lights[0].profile == resident->image);
    CHECK(desc.lights[0].profileSolidAngle == resident->solidAngle);
    CHECK(desc.lights[0].gobo == goboImage.value_or(renderer::ImageId{}));
    CHECK(desc.particles.empty()); // No simulation time has passed yet.
    CHECK(desc.decals.size() == 1);
    unwrap(fixture.renderer->renderFrame(desc, {.extent = kExtent}), "renderFrame");

    // Particles follow simulation time: 600/s over one 1/60 s tick, none while time stands still,
    // and a revision change restarts them.
    const auto particlesAfter = [&](std::uint32_t ticks) {
        for (std::uint32_t i = 0; i < ticks; ++i) {
            world.tick();
        }
        unwrap(fixture.device->beginFrame(), "beginFrame");
        const renderer::FrameDesc frame =
            value(builder.build(world, assets, *fixture.renderer), "build");
        unwrap(fixture.renderer->renderFrame(frame, {.extent = kExtent}), "renderFrame");
        return std::vector(frame.particles.begin(), frame.particles.end());
    };
    const std::vector<renderer::ParticleDesc> spawned = particlesAfter(1);
    CHECK(spawned.size() == 10);
    for (const renderer::ParticleDesc& p : spawned) {
        CHECK(p.texture == goboImage.value_or(renderer::ImageId{}));
        CHECK(p.position.y > 0.0); // Along local +Y, within the step.
        CHECK(p.position.y < (1.0 / 60.0) + 1e-6);
    }
    CHECK(particlesAfter(0).size() == 10);
    CHECK(particlesAfter(2).size() == 30);
    for (const runtime::Entity e : world.registry().entities()) {
        if (world.registry().get<runtime::ParticleEmitter>(e) != nullptr) {
            unwrap(world.apply(runtime::SetTransform{.entity = e, .transform = {}}), "apply");
        }
    }
    CHECK(particlesAfter(0).empty());

    // Recooking the texture alone republishes it at the next reload, for the gobo and the
    // particles alike; until then the old image stays bound.
    png.clear();
    const std::array<std::uint8_t, 64> white = [] {
        std::array<std::uint8_t, 64> texels{};
        texels.fill(255);
        return texels;
    }();
    REQUIRE(stbi_write_png_to_func(
                [](void* context, void* data, int length) {
                    const std::span bytes(static_cast<const std::byte*>(data),
                                          static_cast<std::size_t>(length));
                    auto* sink = static_cast<std::vector<std::byte>*>(context);
                    sink->insert(sink->end(), bytes.begin(), bytes.end());
                },
                &png, 4, 4, 4, white.data(), 16) != 0);
    write("gobo.png", png);
    cooker = value(cooker::Cooker::open({.sourceRoot = source, .outDir = out}), "reopen");
    CHECK(value(cooker.cookAll(), "recook").misses >= 1);
    CHECK(assets.findImage(gobo) == goboImage);
    CHECK(value(assets.reload(*fixture.renderer), "reload") == 1);
    const std::optional<renderer::ImageId> recooked = assets.findImage(gobo);
    REQUIRE(recooked.has_value());
    CHECK(recooked != goboImage);
    unwrap(fixture.device->beginFrame(), "beginFrame");
    const renderer::FrameDesc next =
        value(builder.build(world, assets, *fixture.renderer), "build");
    REQUIRE(next.lights.size() == 1);
    CHECK(next.lights[0].gobo == recooked.value_or(renderer::ImageId{}));
    unwrap(fixture.renderer->renderFrame(next, {.extent = kExtent}), "renderFrame");
    const std::vector<renderer::ParticleDesc> respawned = particlesAfter(1);
    REQUIRE_FALSE(respawned.empty());
    CHECK(respawned.front().texture == recooked.value_or(renderer::ImageId{}));
    CHECK(value(assets.reload(*fixture.renderer), "reload") == 0);

    // A build that fails on an unresolved particle texture changes no history: once the texture
    // is resident, the retry still resets for the edit that preceded the failure.
    unwrap(world.apply(runtime::SpawnEntity{
               .name = "sparks",
               .particleEmitter = runtime::ParticleEmitter{.rate = 600.0F, .texture = spark}}),
           "apply");
    unwrap(fixture.device->beginFrame(), "beginFrame");
    CHECK_FALSE(builder.build(world, assets, *fixture.renderer).has_value());
    const renderer::ImageId sparkImage = value(assets.loadImage(*fixture.renderer, spark), "load");
    const renderer::FrameDesc retried =
        value(builder.build(world, assets, *fixture.renderer), "build");
    CHECK(retried.resetHistory);
    unwrap(fixture.renderer->renderFrame(retried, {.extent = kExtent}), "renderFrame");
    const std::vector<renderer::ParticleDesc> sparks = particlesAfter(1);
    CHECK(std::ranges::any_of(
        sparks, [&](const renderer::ParticleDesc& p) { return p.texture == sparkImage; }));
    unwrap(fixture.device->waitIdle(), "waitIdle");
}

namespace {

/// A cooked triangle with toon parameters in the middle of the view, its front to the camera, and a
/// ToonKey light of 1000 lx.
struct ToonLeaf {
    kagami::test::ScratchDir scratch{"toon-assets-test"};
    RendererFixture fixture;
    runtime::AssetLibrary assets;
    World world;
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*fixture.renderer), "FrameBuilder");

    /// `toon`: the members of the material's override; `rotation`: of the light, as JSON.
    ToonLeaf(std::string_view toon, std::string_view rotation) : world(load(toon, rotation)) {}

    [[nodiscard]] World load(std::string_view toon, std::string_view rotation) {
        const std::filesystem::path source = scratch.path() / "source";
        const std::filesystem::path out = scratch.path() / "out";
        const Guid model = deriveGuid(Guid{}, "toon-assets-model");
        const Guid scene = deriveGuid(Guid{}, "toon-assets-scene");
        std::filesystem::create_directories(source);
        const auto write = [&source](const std::string& name, std::string_view text) {
            unwrap(platform::writeFileAtomic(source / name, std::as_bytes(std::span(text))),
                   "write");
        };
        unwrap(platform::writeFileAtomic(source / "leaf.glb",
                                         triangleGlb(R"({"name":"Leaf","pbrMetallicRoughness":)"
                                                     R"({"metallicFactor":0}})")),
               "write");
        write("leaf.glb.meta.json", std::format(R"({{"guid": "{}", "toon": {{"Leaf": {{{}}}}}}})",
                                                toString(model), toon));
        write("scene.scene.json",
              std::format(R"({{"schema_version": 16, )"
                          R"("resources": {{"Camera": {{"position": [0.3, 1.6, 3]}}}}, )"
                          R"("entities": [{{"id": 1, "components": {{"Transform": {{}}, )"
                          R"("Model": {{"asset": "{}"}}}}}}, )"
                          R"({{"id": 2, "components": {{"Transform": {{"rotation": {}}}, )"
                          R"("Light": {{"intensity": 1000, "response": "ToonKey"}}}}}}]}})",
                          toString(model), rotation));
        write("scene.scene.json.meta.json", std::format(R"({{"guid": "{}"}})", toString(scene)));
        auto cooker = value(cooker::Cooker::open({.sourceRoot = source, .outDir = out}), "open");
        CHECK(value(cooker.cookAll(), "cookAll").misses == 2);
        assets = value(runtime::AssetLibrary::open(out), "open");
        return value(World::create(value(assets.loadScene(*fixture.renderer, scene), "loadScene")),
                     "World::create");
    }

    /// Radiance in the center of the next frame, which should have `lights` lights, one the key.
    [[nodiscard]] std::array<float, 3> center(std::size_t lights) {
        unwrap(fixture.device->beginFrame(), "beginFrame");
        renderer::FrameDesc desc = value(builder.build(world, assets, *fixture.renderer), "build");
        CHECK(desc.lights.size() == lights);
        CHECK(std::ranges::count_if(desc.lights, &renderer::LightDesc::toonKey) == 1);
        desc.indirectLighting = false;
        unwrap(fixture.renderer->renderFrame(
                   desc, {.extent = kExtent, .readbacks = renderer::Readback::Radiance}),
               "renderFrame");
        const auto radiance = value(fixture.renderer->readback(), "readback").radiance;
        const std::size_t at =
            ((std::size_t{kExtent.height} / 2 * kExtent.width) + (kExtent.width / 2)) * 4;
        return {radiance[at], radiance[at + 1], radiance[at + 2]};
    }
};

} // namespace

TEST_CASE("a cooked toon material answers the world's ToonKey light") {
    // The light shines along +Z onto the back of the triangle, whose front the camera sees.
    ToonLeaf leaf(R"("shadeColor": [0, 0.5, 0])", "[0, 1, 0, 0]");
    // Rec.709 green 0.5 in Rec.2020, times 1000 lx / pi.
    const std::array expected{0.3293F, 0.9195F, 0.0880F};
    const auto shaded = leaf.center(1);
    for (std::size_t c = 0; c < 3; ++c) {
        CHECK(shaded.at(c) == doctest::Approx(500.0F * expected.at(c) / kPi).epsilon(0.005));
    }
    // The first key light stays the key; the second one is physical, and here behind the surface.
    unwrap(leaf.world.apply(runtime::SpawnEntity{
               .name = "second",
               .light =
                   runtime::Light{.intensity = 500.0F, .response = runtime::LightResponse::ToonKey},
               .transform = {.rotation = {0.0F, 1.0F, 0.0F, 0.0F}}}),
           "apply");
    CHECK(leaf.center(2)[1] == doctest::Approx(shaded[1]).epsilon(0.005));
    unwrap(leaf.fixture.device->waitIdle(), "waitIdle");
}

TEST_CASE("a cooked hair material adds its highlights to the lit side") {
    // Light and camera face the triangle, so the highlight without a shift is at its peak.
    ToonLeaf leaf(
        R"("model": "hair", "primaryColor": [0.5, 0.5, 0.5], "secondaryColor": [0, 0, 0])",
        "[0, 0, 0, 1]");
    for (const float channel : leaf.center(1)) {
        CHECK(channel == doctest::Approx(1500.0F / kPi).epsilon(0.01));
    }
    unwrap(leaf.fixture.device->waitIdle(), "waitIdle");
}

TEST_CASE("an animated model poses its skins at the interpolated time") {
    const kagami::test::ScratchDir scratch("animated-model");
    const std::filesystem::path source = scratch.path() / "source";
    const std::filesystem::path out = scratch.path() / "out";
    const Guid rig = deriveGuid(Guid{}, "animated-rig");
    std::filesystem::create_directories(source);
    unwrap(platform::writeFileAtomic(source / "rig.glb", rigGlb()), "write");
    writeText(source / "rig.glb.meta.json",
              std::format(R"({{"guid": "{}", "head": "tip"}})", toString(rig)));
    REQUIRE(cook(source, out).failed == 0);

    const RendererFixture f;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(out), "open");
    const std::uint32_t index = value(assets.load(*f.renderer, rig), "load");
    REQUIRE(assets.at(index).animation != nullptr);
    const animation::AnimationSet& set = *assets.at(index).animation;
    World world{value(World::create(runtime::Registry{}), "World::create")};
    // Between the bodies at z 0 and the still parts at z 3.
    unwrap(world.apply(runtime::SetCamera{.camera = {.position = {0.0, 1.5, 2.5}}}), "camera");
    // The tip is halfway through its turn at 0.5 s; a tick advances the clip by 0.1 s.
    runtime::Animator bend{.time = 0.5, .speed = 6.0F};
    std::ranges::copy(std::string_view("bend"), bend.clip.begin());
    const auto spawn = [&](std::optional<runtime::Animator> animator, double x) {
        return value(world.apply(runtime::SpawnEntity{.name = "rig",
                                                      .model = rig,
                                                      .animator = animator,
                                                      .transform = {.position = {x, 0.0, 0.0}}}),
                     "spawn")
            .entity;
    };
    const runtime::Entity bending = spawn(bend, -0.5);
    spawn({}, 0.75);
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*f.renderer), "FrameBuilder");
    renderer::FrameReadback last;
    const auto frame = [&] {
        unwrap(f.device->beginFrame(), "beginFrame");
        const renderer::FrameDesc desc = value(builder.build(world, assets, *f.renderer), "build");
        unwrap(f.renderer->renderFrame(
                   desc, {.extent = kExtent, .readbacks = renderer::Readback::Motion}),
               "renderFrame");
        last = value(f.renderer->readback(), "readback");
        return desc;
    };
    // The body's palette at `seconds` of the clip, or at rest.
    const auto palette = [&](std::optional<double> seconds) {
        animation::Pose pose;
        if (seconds) {
            set.evaluate(0, *seconds, true, pose);
        } else {
            set.rest(pose);
        }
        std::vector<gpu::Float3x4> matrices(set.skins()[0].joints.size());
        set.skinMatrices(0, pose, matrices);
        return matrices;
    };
    const auto same = [](std::span<const gpu::Float3x4> a, const std::vector<gpu::Float3x4>& b) {
        return std::ranges::equal(std::as_bytes(a), std::as_bytes(std::span(b)));
    };
    const auto moving = [&] {
        std::size_t count = 0;
        for (std::size_t i = 0; i < last.motion.size(); i += 2) {
            count += std::hypot(last.motion[i], last.motion[i + 1]) > 0.05F ? 1U : 0U;
        }
        return count;
    };

    const renderer::FrameDesc first = frame();
    REQUIRE(first.poses.size() == 6); // Body, prop and head for each of the two entities.
    REQUIRE(first.instances.size() == 6);
    CHECK(first.instances[0].pose == 0);
    CHECK(first.instances[1].pose == 1);
    CHECK(first.instances[2].pose == renderer::kNoPose); // The part no clip moves.
    CHECK(first.instances[3].pose == 3);
    CHECK(f.renderer->stats().skinning.dispatches == 4);
    CHECK(same(first.poses[0].current, palette(0.5)));
    CHECK(same(first.poses[0].previous, palette(0.5)));
    CHECK(same(first.poses[3].current, palette({})));
    CHECK(moving() == 0);
    // The head turned with the tip, by 45 degrees; that of the other entity did not.
    const float half = std::numbers::sqrt2_v<float> / 2.0F;
    CHECK(length(first.poses[0].headUp - Vec3{-half, half, 0.0F}) < 2e-3F);
    CHECK(length(first.poses[0].headForward - Vec3{0.0F, 0.0F, 1.0F}) < 2e-3F);
    CHECK(length(first.poses[3].headUp - Vec3{0.0F, 1.0F, 0.0F}) < 1e-4F);

    // Between two ticks, and with last frame's pose for motion.
    world.advance(kTickNs + (kTickNs / 2));
    CHECK(world.tickIndex() == 1);
    constexpr double kSecondTime = 0.5 + (6.0 / World::kTicksPerSecond);
    const double shown = std::lerp(0.5, kSecondTime, world.interpolationAlpha());
    const renderer::FrameDesc second = frame();
    CHECK(same(second.poses[0].current, palette(shown)));
    CHECK(same(second.poses[0].previous, palette(0.5)));
    CHECK(same(second.poses[3].previous, palette({})));
    CHECK(moving() > 50);

    // A rollback restores the palettes, and a clip that the model lacks shows the rest pose.
    unwrap(world.begin(), "begin");
    runtime::Animator unknown = *world.registry().get<runtime::Animator>(bending);
    unknown.clip.front() = 'B';
    unwrap(world.apply(runtime::SetAnimator{.entity = bending, .animator = unknown}), "apply");
    CHECK(same(frame().poses[0].current, palette({})));
    unwrap(world.rollback(), "rollback");
    world.setPaused(true);
    CHECK(same(frame().poses[0].current, palette(kSecondTime)));
    CHECK(same(frame().poses[0].previous, palette(kSecondTime)));
    CHECK(moving() == 0);
    unwrap(f.device->waitIdle(), "waitIdle");
}

TEST_CASE("rect-light proxy materials are reused across light churn; hidden rects get none") {
    RendererFixture fixture;
    const runtime::AssetLibrary assets;
    World world{value(World::create(runtime::Registry{}), "World::create")};
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*fixture.renderer), "FrameBuilder");
    const runtime::Light rect{.kind = runtime::LightKind::Rect, .intensity = 10.0F};
    const auto spawnRect = [&] {
        return value(world.apply(runtime::SpawnEntity{.name = "panel", .light = rect}), "apply")
            .entity;
    };
    const runtime::Entity live = spawnRect(); // Stays for the whole run.
    // A camera-hidden rect lights the scene but never gets a proxy.
    runtime::Light hidden = rect;
    hidden.camera = runtime::CameraVisibility::Hidden;
    unwrap(world.apply(runtime::SpawnEntity{.name = "hidden", .light = hidden}), "apply");
    std::vector<renderer::MaterialId> proxies;
    runtime::Entity churned = spawnRect();
    for (int i = 0; i < 300; ++i) {
        unwrap(fixture.device->beginFrame(), "beginFrame");
        const renderer::FrameDesc desc =
            value(builder.build(world, assets, *fixture.renderer), "build");
        CHECK(std::ranges::count_if(desc.instances, &renderer::InstanceDesc::lightProxy) == 2);
        CHECK(desc.lights.size() == 3);
        for (const renderer::InstanceDesc& instance : desc.instances) {
            if (instance.lightProxy && !std::ranges::contains(proxies, instance.material)) {
                proxies.push_back(instance.material);
            }
        }
        unwrap(fixture.renderer->renderFrame(desc, {.extent = kExtent}), "renderFrame");
        unwrap(world.apply(runtime::RemoveEntity{.entity = churned}), "apply");
        churned = spawnRect();
    }
    // The live light keeps its material. A build retires removed lights after placing the new
    // ones, so the churned light alternates between two slots instead of adding one per cycle.
    CHECK(proxies.size() == 3);
    CHECK(world.registry().get<runtime::Light>(live) != nullptr);
    unwrap(fixture.device->waitIdle(), "waitIdle");
}

TEST_CASE("decal materials follow their component and are reused across decal churn") {
    RendererFixture fixture;
    const runtime::AssetLibrary assets;
    World world{value(World::create(runtime::Registry{}), "World::create")};
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*fixture.renderer), "FrameBuilder");
    const auto spawnDecal = [&](float opacity) {
        return value(world.apply(runtime::SpawnEntity{.name = "decal",
                                                      .decal = runtime::Decal{.opacity = opacity}}),
                     "apply")
            .entity;
    };
    spawnDecal(1.0F); // Stays for the whole run.
    std::vector<renderer::MaterialId> materials;
    runtime::Entity churned = spawnDecal(0.5F);
    for (int i = 0; i < 100; ++i) {
        unwrap(fixture.device->beginFrame(), "beginFrame");
        const renderer::FrameDesc desc =
            value(builder.build(world, assets, *fixture.renderer), "build");
        REQUIRE(desc.decals.size() == 2);
        for (const renderer::DecalDesc& decal : desc.decals) {
            if (!std::ranges::contains(materials, decal.material)) {
                materials.push_back(decal.material);
            }
        }
        unwrap(fixture.renderer->renderFrame(desc, {.extent = kExtent}), "renderFrame");
        unwrap(world.apply(runtime::RemoveEntity{.entity = churned}), "apply");
        churned = spawnDecal(0.25F * static_cast<float>(i % 4));
    }
    // As for rect-light proxies: the churned decal alternates between two material slots.
    CHECK(materials.size() == 3);
    unwrap(fixture.device->waitIdle(), "waitIdle");
}

TEST_CASE("R-DI: ReSTIR DI on the A4 room against the reference") {
    RoomFixture room;
    unwrap(room.device->beginFrame(), "beginFrame");
    renderer::FrameDesc frame =
        value(room.builder.build(room.world, room.assets, *room.renderer), "build");
    // The first build sees no previous camera, so the camera is static. DI only: the gate measures
    // ReSTIR DI, and indirect lighting would add its own noise to both sides.
    frame.indirectLighting = false;
    const renderer::FrameTarget target{.extent = kGateExtent};
    unwrap(room.renderer->renderFrame(frame, target), "renderFrame"); // Closes the build's frame.

    const renderer::FrameReadback reference =
        renderReference(*room.device, *room.renderer, frame, target);
    const renderer::FrameReadback realtime =
        renderRealtime(*room.device, *room.renderer, frame, target);
    const GateMetrics m = compareToReference(reference, realtime);
    MESSAGE("R-DI A4 room: mean luminance error " << m.meanError << ", p95 " << m.p95Error
                                                  << ", mean FLIP " << m.flip);
    CHECK(m.nonFinite == 0);
    CHECK(m.meanError <= 0.03);
    CHECK(m.p95Error <= 0.15);
    CHECK(m.flip <= 0.04F);
}

TEST_CASE("R-GI: ReSTIR DI and GI on the A4 room against the reference") {
    RoomFixture room;
    unwrap(room.device->beginFrame(), "beginFrame");
    const renderer::FrameDesc frame =
        value(room.builder.build(room.world, room.assets, *room.renderer), "build");
    REQUIRE(frame.indirectLighting);
    const renderer::FrameTarget target{.extent = kGateExtent};
    unwrap(room.renderer->renderFrame(frame, target), "renderFrame"); // Closes the build's frame.

    const renderer::FrameReadback reference =
        renderReference(*room.device, *room.renderer, frame, target);
    // The denoised image four frames after a reset. A filter that drops the bright outliers of a
    // short history instead of spreading them shows up as a dark start (docs/rendering.md §6.2).
    const GateMetrics start =
        compareToReference(reference, renderGateFrames(*room.device, *room.renderer, frame, target,
                                                       4, renderer::Accumulation::Temporal, 4,
                                                       renderer::Accumulation::Temporal));
    MESSAGE("R-GI A4 room, frame 4: mean luminance error "
            << start.meanError << ", p95 " << start.p95Error << ", mean FLIP " << start.flip);
    // Measured 0.019 and 0.078; 0.287 and 0.347 with the rejected weight normalized away.
    CHECK(start.meanError <= 0.08);
    CHECK(start.flip <= 0.15F);
    // Every GI rate (docs/rendering.md §5.2.1) against the same reference.
    struct Rate {
        renderer::GiRate rate;
        const char* name;
    };
    constexpr std::array kRates{Rate{renderer::GiRate::Full, "full"},
                                Rate{renderer::GiRate::Checkerboard, "checkerboard"},
                                Rate{renderer::GiRate::Quarter, "quarter"}};
    for (const Rate& rate : kRates) {
        // doctest prints a const char* as a pointer.
        const std::string rateName(rate.name);
        CAPTURE(rateName);
        renderer::FrameDesc tier = frame;
        tier.giRate = rate.rate;
        const renderer::FrameReadback realtime =
            renderRealtime(*room.device, *room.renderer, tier, target);
        const GateMetrics m = compareToReference(reference, realtime);
        MESSAGE("R-GI A4 room (" << rateName << "): mean luminance error " << m.meanError
                                 << ", p95 " << m.p95Error << ", mean FLIP " << m.flip);
        CHECK(m.nonFinite == 0);
        CHECK(m.meanError <= 0.05);
        CHECK(m.p95Error <= 0.20);
        CHECK(m.flip <= 0.06F);
    }
}

namespace {

/// Milliseconds the graphics queue spent on the published frame, as the dynamic-resolution
/// controller measures it; nullopt without timings.
std::optional<double> graphicsMs(const renderer::GpuStats& stats, double periodNs) {
    std::uint64_t ticks = 0;
    std::uint64_t end = 0;
    for (const rg::PassTiming& pass : stats.passes) {
        if (pass.queue == rhi::QueueType::Graphics && pass.end > end) {
            ticks += pass.end - std::max(pass.begin, end);
            end = pass.end;
        }
    }
    if (ticks == 0) {
        return std::nullopt;
    }
    return static_cast<double>(ticks) * periodNs * 1e-6;
}

[[nodiscard]] double percentile(std::vector<double> values, double p) {
    const auto rank = static_cast<std::size_t>(p * static_cast<double>(values.size() - 1));
    std::ranges::nth_element(values, values.begin() + static_cast<std::ptrdiff_t>(rank));
    return values[rank];
}

} // namespace

// docs/rendering.md §7.3 controller gate: a 2000-frame camera random walk through the A4 room at
// 1440p, with a frame budget the nominal scale (0.75) misses on any GPU.
TEST_CASE("dynamic resolution holds the frame budget on a random walk" *
          doctest::test_suite("gpu-perf")) {
    RoomFixture room;
    constexpr platform::Extent kNative{2560, 1440};
    constexpr std::uint32_t kWarmup = 60;
    constexpr std::uint32_t kFrames = 2000;
    constexpr std::size_t kWindow = 60;
    const double period = room.device->timestampPeriod();
    const renderer::CameraDesc start = [&room] {
        room.world.advance(kTickNs);
        return value(room.builder.build(room.world, room.assets, *room.renderer), "build").camera;
    }();

    Pcg32 random(7, 11);
    renderer::CameraDesc camera = start;
    float yaw = 0.0F;
    const auto render = [&](const renderer::Upscaling& upscaling) {
        const renderer::CameraDesc previous = camera;
        // A bounded walk: ±1 cm steps inside a 1 m box, ±0.3° yaw inside ±20°.
        const auto stepAxis = [&random](double p, double origin) {
            const double next = p + ((random.nextFloat01() - 0.5) * 0.02);
            return std::clamp(next, origin - 0.5, origin + 0.5);
        };
        camera.position = {stepAxis(camera.position.x, start.position.x),
                           stepAxis(camera.position.y, start.position.y),
                           stepAxis(camera.position.z, start.position.z)};
        yaw = std::clamp(yaw + ((random.nextFloat01() - 0.5F) * 0.0105F), -0.35F, 0.35F);
        camera.rotation = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, yaw) * start.rotation;
        room.world.advance(kTickNs);
        unwrap(room.device->beginFrame(), "beginFrame");
        renderer::FrameDesc desc =
            value(room.builder.build(room.world, room.assets, *room.renderer), "build");
        desc.camera = camera;
        desc.previousCamera = previous;
        desc.upscaling = upscaling;
        unwrap(room.renderer->renderFrame(desc, {.extent = kNative}), "renderFrame");
        return room.renderer->stats();
    };

    // The nominal scale's frame time sets the budget at 70 % of it.
    std::vector<double> nominal;
    for (std::uint32_t i = 0; i < kWarmup; ++i) {
        const renderer::GpuStats stats = render(renderer::Taau{.renderScale = 0.75F});
        if (const auto ms = graphicsMs(stats, period); ms && i >= kWarmup / 2) {
            nominal.push_back(*ms);
        }
    }
    REQUIRE(!nominal.empty());
    const auto budget = static_cast<float>(0.7 * percentile(nominal, 0.5));

    // widths[i]: internal width of frame i; timings published with frame i belong to frame i - 2.
    const renderer::Taau dynamic{.renderScale = 0.75F, .frameBudgetMs = budget};
    std::vector<std::uint32_t> widths;
    std::vector<double> settled;
    std::uint32_t minimumWidth = UINT32_MAX;
    for (std::uint32_t i = 0; i < kFrames; ++i) {
        const renderer::GpuStats stats = render(dynamic);
        widths.push_back(stats.internalExtent.width);
        minimumWidth = std::min(minimumWidth, stats.internalExtent.width);
        const auto ms = graphicsMs(stats, period);
        // Frames after the first 120 are steady state; frames pinned at 0.5 are exempt.
        if (ms && i >= 120 && widths[i - 2] > kNative.width / 2) {
            settled.push_back(*ms);
        }
    }
    std::size_t maxChanges = 0;
    for (std::size_t first = 0; first + kWindow <= widths.size(); ++first) {
        std::size_t changes = 0;
        for (std::size_t i = first + 1; i < first + kWindow; ++i) {
            changes += widths[i] != widths[i - 1] ? 1U : 0U;
        }
        maxChanges = std::max(maxChanges, changes);
    }
    const double p95 = settled.empty() ? 0.0 : percentile(settled, 0.95);
    MESSAGE(std::format("budget {:.3f} ms, p95 {:.3f} ms ({} frames), internal width {}..{}, "
                        "at most {} scale changes per {} frames",
                        budget, p95, settled.size(), minimumWidth,
                        *std::ranges::max_element(widths), maxChanges, kWindow));
    CHECK(maxChanges <= 6);
    CHECK(p95 <= 1.10 * budget);
}

} // namespace kagami::test

// SPDX-License-Identifier: Apache-2.0
// GPU resource lifetime through the cooked asset library.
#include "cooker_fixtures.hpp"
#include "renderer_fixtures.hpp"
#include "renderer_test_access.hpp"
#include "scratch_dir.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <cooker.hpp>
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace kagami::test {
namespace {

using runtime::World;

constexpr platform::Extent kExtent{320, 180};

/// As if the file had been written a second later. MinGW's std::filesystem reads whole seconds, and
/// a test cooks twice in one.
void writtenLater(const std::filesystem::path& path) {
    std::filesystem::last_write_time(path, std::filesystem::last_write_time(path) +
                                               std::chrono::seconds(1));
}

} // namespace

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
    renderer::MeshId previousMesh{};
    for (int cycle = 0; cycle < 2; ++cycle) {
        const auto d = value(assets.load(*f.renderer, dark), "load dark");
        const auto mesh = assets.at(d).parts.front().mesh;
        CHECK(mesh != previousMesh);
        CHECK(renderer::RendererTestAccess::emitterGeometryBytes(*f.renderer, mesh) == 0);
        const auto l = value(assets.load(*f.renderer, lit), "load lit");
        const auto& part = assets.at(l).parts.front();
        REQUIRE(part.mesh == mesh);
        CHECK(renderer::RendererTestAccess::emitterGeometryBytes(*f.renderer, mesh) > 0);

        const auto camera = cameraAt({0.0, 0.0, 3.0});
        const auto at = placeAt({});
        const std::array instances{renderer::InstanceDesc{
            .mesh = mesh, .material = part.material, .current = at, .previous = at}};
        static_cast<void>(f.render({.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .accumulation = renderer::Accumulation::Mean},
                                   {.extent = kExtent, .readbacks = renderer::Readback::Radiance}));
        CHECK(renderer::RendererTestAccess::emitterGeometryBytes(*f.renderer, mesh) == 0);

        // Reloading must allocate a fresh mesh and repeat the same dark-to-emissive promotion.
        assets.unload(*f.renderer, {});
        CHECK_FALSE(assets.find(dark).has_value());
        CHECK_FALSE(assets.find(lit).has_value());
        CHECK(f.renderer->triangleCount(mesh) == 0);
        previousMesh = mesh;
    }
}

TEST_CASE("a material asset looks like the same values in a model, and edits show before a cook") {
    const ScratchDir scratch("material-asset");
    const auto source = scratch.path() / "source";
    const auto out = scratch.path() / "out";
    std::filesystem::create_directories(source);
    constexpr std::string_view kValues =
        R"({"baseColor": [0.7, 0.2, 0.1, 1], "metallic": 0.5, "roughness": 0.4})";
    const Guid red = deriveGuid(Guid{}, "red-box");
    const Guid plain = deriveGuid(Guid{}, "plain-box");
    const Guid paint = deriveGuid(Guid{}, "paint");
    writeText(source / "red.procmesh.json",
              std::format(R"({{"shape": "box", "material": {}}})", kValues));
    writeText(source / "plain.procmesh.json", R"({"shape": "box", "material": {}})");
    writeText(source / "paint.material.json", kValues);
    for (const auto& [name, guid] :
         {std::pair{"red.procmesh.json", red}, std::pair{"plain.procmesh.json", plain},
          std::pair{"paint.material.json", paint}}) {
        writeText(source / (std::string(name) + ".meta.json"),
                  std::format(R"({{"guid": "{}"}})", toString(guid)));
    }
    REQUIRE(cook(source, out).failed == 0);

    RendererFixture f;
    auto assets = value(runtime::AssetLibrary::open(out), "open assets");
    const auto camera = cameraAt({0.0, 0.0, 3.0});
    const auto at = placeAt({});
    const std::array lights{renderer::LightDesc{.type = renderer::LightType::Rect,
                                                .placement = placeAt({0.0, 0.0, 4.0}),
                                                .intensity = 4000.0F,
                                                .size = {1.0F, 1.0F}}};
    const auto imageOf = [&](renderer::MeshId mesh, renderer::MaterialId material) {
        const std::array instances{renderer::InstanceDesc{
            .mesh = mesh, .material = material, .current = at, .previous = at}};
        return f
            .render({.camera = camera,
                     .previousCamera = camera,
                     .instances = instances,
                     .lights = lights,
                     .accumulation = renderer::Accumulation::Mean},
                    {.extent = kExtent, .readbacks = renderer::Readback::Radiance})
            .radiance;
    };
    const auto part = [&](const Guid& model) {
        return assets.at(value(assets.load(*f.renderer, model), "load model")).parts.front();
    };
    const auto own = part(red);
    const auto other = part(plain);
    const auto material = value(assets.loadMaterial(*f.renderer, paint), "loadMaterial");
    const auto expected = imageOf(own.mesh, own.material);
    CHECK(imageOf(other.mesh, material) == expected);
    CHECK(imageOf(other.mesh, other.material) != expected);

    unwrap(assets.editMaterial(*f.renderer, paint,
                               {.material = {.baseColorFactor = {0.1F, 0.6F, 0.1F, 1.0F}}}),
           "editMaterial");
    const auto edited = imageOf(other.mesh, material);
    CHECK(edited != expected);

    // What was saved takes the place of the edit, under the same id.
    writeText(source / "paint.material.json", R"({"baseColor": [0.1, 0.1, 0.8, 1]})");
    REQUIRE(cook(source, out).failed == 0);
    writtenLater(out / "manifest.bin");
    CHECK(value(assets.reload(*f.renderer), "reload") == 1);
    CHECK(assets.findMaterial(paint) == material);
    const auto saved = imageOf(other.mesh, material);
    CHECK(saved != expected);
    CHECK(saved != edited);
}

TEST_CASE("a streamed texture has a whole image for loadImage and no file held open") {
    const ScratchDir scratch("streamed-texture");
    const auto source = scratch.path() / "source";
    const auto out = scratch.path() / "out";
    const Guid model = deriveGuid(Guid{}, "streamed-texture-model");
    std::filesystem::create_directories(source);
    unwrap(platform::writeFileAtomic(
               source / "leaf.glb",
               triangleGlb(R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0}}})", {},
                           std::array<std::uint32_t, 3>{0, 1, 2}, pngOf(512))),
           "write");
    writeText(source / "leaf.glb.meta.json", std::format(R"({{"guid": "{}"}})", toString(model)));
    REQUIRE(cook(source, out).failed == 0);

    RendererFixture f;
    auto assets = value(runtime::AssetLibrary::open(out), "open assets");
    unwrap(assets.enableStreaming(), "enableStreaming");
    const auto& entries = assets.manifest().entries;
    const auto texture = std::ranges::find(entries, runtime::cooked::AssetType::Texture,
                                           [](const auto& entry) { return entry.type; });
    REQUIRE(texture != entries.end());
    const auto artifact = out / runtime::Manifest::pathOf(*texture);
    const auto& leaf = assets.at(value(assets.load(*f.renderer, model), "load model"));

    // The reference mode wants every level, wherever the camera looks.
    const auto camera = cameraAt({0.0, 0.0, 3.0});
    const auto at = placeAt({});
    const std::array instances{renderer::InstanceDesc{.mesh = leaf.parts.front().mesh,
                                                      .material = leaf.parts.front().material,
                                                      .current = at,
                                                      .previous = at}};
    const auto frame = [&] {
        unwrap(f.device->beginFrame(), "beginFrame");
        unwrap(f.renderer->renderFrame({.camera = camera,
                                        .previousCamera = camera,
                                        .instances = instances,
                                        .accumulation = renderer::Accumulation::Converge},
                                       {.extent = kExtent}),
               "renderFrame");
    };
    frame();
    const auto requests = f.renderer->residencyRequests();
    REQUIRE_FALSE(requests.empty());
    const auto* wanted = std::get_if<renderer::ImageMip>(&requests.front());
    REQUIRE(wanted != nullptr);
    const renderer::ImageId streamed = wanted->image;
    const auto topLevel = [&](renderer::ImageId id) {
        return renderer::RendererTestAccess::topLevel(*f.renderer, id);
    };
    CHECK(topLevel(streamed) == 2); // 128 x 128

    const auto whole = value(assets.loadImage(*f.renderer, texture->guid), "loadImage");
    CHECK(whole != streamed);
    CHECK(topLevel(whole) == 0);

    // Between reads the file can go away, and streaming goes on once it is back.
    const auto away = scratch.path() / "away";
    std::filesystem::rename(artifact, away);
    for (int i = 0; i < 2; ++i) {
        unwrap(assets.stream(*f.renderer), "stream without the file");
        CHECK(assets.streamingReads() == 0);
        frame();
    }
    CHECK(topLevel(streamed) == 2);
    std::filesystem::rename(away, artifact);
    for (int i = 0; i < 1000 && topLevel(streamed) != 0; ++i) {
        unwrap(assets.stream(*f.renderer), "stream");
        frame();
    }
    CHECK(topLevel(streamed) == 0);

    // Both images belong to the library.
    assets.unload(*f.renderer, {});
    CHECK_FALSE(f.renderer->removeImage(streamed).has_value());
    CHECK_FALSE(f.renderer->removeImage(whole).has_value());
    unwrap(f.device->waitIdle(), "waitIdle");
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
    // A standalone texture changes alongside the model so both release paths are exercised.
    const Guid decal = deriveGuid(Guid{}, "hot-reload-decal");
    unwrap(platform::writeFileAtomic(source / "decal.png", pngOf(16)), "write decal");
    write("decal.png.meta.json", std::format(R"({{"guid": "{}"}})", toString(decal)));
    CHECK(cook().misses == 1);
    writtenLater(out / "manifest.bin");
    CHECK(value(assets.reload(*fixture.renderer), "reload manifest") == 0);
    const renderer::ImageId beforeImage = value(assets.loadImage(*fixture.renderer, decal), "load");

    write("box.procmesh.json", R"({"shape": "box", "min": [-1, -1, -1], "max": [1, 1, 1]})");
    unwrap(platform::writeFileAtomic(source / "decal.png", pngOf(32)), "rewrite decal");
    const cooker::CookStats stats = cook();
    CHECK(stats.misses == 2);
    CHECK(stats.hits == 1);
    writtenLater(out / "manifest.bin");
    // The edit lands between two frames: the next frame draws the re-uploaded mesh and the
    // replaced mesh and standalone image are released.
    CHECK(value(assets.reload(*fixture.renderer), "reload") == 2);
    CHECK(assets.at(index).parts.front().mesh != before);
    CHECK(fixture.renderer->triangleCount(before) == 0);
    const auto afterImage = assets.findImage(decal);
    REQUIRE(afterImage.has_value());
    CHECK(afterImage != beforeImage);
    CHECK_FALSE(fixture.renderer->removeImage(beforeImage).has_value());
    CHECK(assets.at(index).boundsMax.x == doctest::Approx(1.0F));
    CHECK(frame().pick.value_or(renderer::PickHit{}).hit);
    CHECK(value(assets.reload(*fixture.renderer), "reload") == 0);
}

TEST_CASE("a failed hot reload is reported once and leaves no materials behind") {
    const ScratchDir scratch("failed-reload-test");
    const auto source = scratch.path() / "source";
    const auto out = scratch.path() / "out";
    std::filesystem::create_directories(source);
    const auto write = [](const std::filesystem::path& path, std::string_view text) {
        unwrap(platform::writeFileAtomic(path, std::as_bytes(std::span(text))), "write");
    };
    const auto cook = [&] {
        auto cooker = value(cooker::Cooker::open({.sourceRoot = source, .outDir = out}), "open");
        static_cast<void>(value(cooker.cookAll(), "cook"));
    };
    const Guid good = deriveGuid(Guid{}, "failed-reload-good");
    const Guid bad = deriveGuid(Guid{}, "failed-reload-bad");
    write(source / "good.procmesh.json", R"({"shape": "box"})");
    write(source / "good.procmesh.json.meta.json",
          std::format(R"({{"guid": "{}"}})", toString(good)));
    write(source / "bad.procmesh.json", R"({"shape": "panel"})");
    write(source / "bad.procmesh.json.meta.json",
          std::format(R"({{"guid": "{}"}})", toString(bad)));
    cook();

    RendererFixture f;
    auto assets = value(runtime::AssetLibrary::open(out), "open assets");
    const auto g = value(assets.load(*f.renderer, good), "load good");
    const auto b = value(assets.load(*f.renderer, bad), "load bad");
    const auto goodMaterials = assets.at(g).materials;
    const auto badMaterials = assets.at(b).materials;
    const auto count = renderer::RendererTestAccess::materialCount(*f.renderer);

    // Both models change; `good` is staged before the missing artifact of `bad` is noticed.
    write(source / "good.procmesh.json", R"({"shape": "box", "material": {"roughness": 0.25}})");
    write(source / "bad.procmesh.json", R"({"shape": "panel", "material": {"roughness": 0.25}})");
    cook();
    const auto manifestPath = out / "manifest.bin";
    writtenLater(manifestPath);
    const auto manifest =
        value(runtime::readManifest(value(platform::readFile(manifestPath), "read manifest")),
              "manifest");
    const auto* entry = manifest.find(bad);
    REQUIRE(entry != nullptr);
    const auto artifact = out / runtime::Manifest::pathOf(*entry);
    const auto away = scratch.path() / "away";
    std::filesystem::rename(artifact, away);
    CHECK_FALSE(assets.reload(*f.renderer).has_value());
    CHECK(renderer::RendererTestAccess::materialCount(*f.renderer) == count);
    CHECK(assets.at(g).materials == goodMaterials);
    CHECK(assets.at(b).materials == badMaterials);

    // Not tried again while the manifest stays, even though it would succeed now.
    std::filesystem::rename(away, artifact);
    CHECK(value(assets.reload(*f.renderer), "same manifest") == 0);
    CHECK(assets.at(g).materials == goodMaterials);

    // Writing it again, with the same content, is a new attempt.
    writtenLater(manifestPath);
    CHECK(value(assets.reload(*f.renderer), "written again") == 2);
    CHECK(renderer::RendererTestAccess::materialCount(*f.renderer) == count);
    CHECK(assets.at(g).materials != goodMaterials);
}

} // namespace kagami::test

// SPDX-License-Identifier: Apache-2.0
// Offline cooker: block-compression error bounds, glTF ingest and the incremental cache.

#include "cook_texture.hpp"
#include "cooker.hpp"
#include "cooker_fixtures.hpp"
#include "ingest_gltf.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/ktx2.hpp>
#include <kagami/runtime/manifest.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <cmp_core.h>
#include <doctest/doctest.h>
#include <stb_image_write.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kagami;
using namespace kagami::test;

[[nodiscard]] float fromHalf(std::uint16_t half) {
    const std::uint32_t bits = half;
    const std::uint32_t exponent = (bits >> 10U) & 0x1FU;
    const std::uint32_t mantissa = bits & 0x3FFU;
    if (exponent == 0) {
        return std::ldexp(static_cast<float>(mantissa), -24);
    }
    return std::ldexp(static_cast<float>(mantissa | 0x400U), static_cast<int>(exponent) - 25);
}

using TempDir = kagami::test::ScratchDir;

} // namespace

TEST_CASE("BC7 encoding of a gradient stays within a small error") {
    constexpr std::uint32_t kSize = 32;
    std::vector<std::uint8_t> rgba(std::size_t{kSize} * kSize * 4);
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const std::size_t i = ((std::size_t{y} * kSize) + x) * 4;
            rgba[i] = static_cast<std::uint8_t>(x * 8);
            rgba[i + 1] = static_cast<std::uint8_t>(y * 8);
            rgba[i + 2] = static_cast<std::uint8_t>((x + y) * 4);
            rgba[i + 3] = static_cast<std::uint8_t>(255 - (x * 4));
        }
    }
    const runtime::Ktx2Image image =
        cooker::encodeRgba8(kSize, kSize, rgba, cooker::TextureRole::Data, nullptr);
    CHECK(image.format == runtime::TextureFormat::Bc7Unorm);
    REQUIRE(image.levels.size() == 6); // 32 .. 1
    for (std::uint32_t level = 0; level < image.levels.size(); ++level) {
        CHECK(image.levels[level].size() == runtime::ktx2LevelBytes(kSize, kSize, level));
    }
    double totalError = 0.0;
    const std::vector<std::byte>& top = image.levels.front();
    for (std::uint32_t by = 0; by < kSize / 4; ++by) {
        for (std::uint32_t bx = 0; bx < kSize / 4; ++bx) {
            std::array<unsigned char, 64> decoded{};
            const std::size_t offset = ((std::size_t{by} * (kSize / 4)) + bx) * 16;
            std::array<unsigned char, 16> block{};
            std::memcpy(block.data(), &top[offset], block.size());
            REQUIRE(DecompressBlockBC7(block.data(), decoded.data(), nullptr) == 0);
            for (std::uint32_t t = 0; t < 64; ++t) {
                const std::uint32_t x = (bx * 4) + ((t / 4) % 4);
                const std::uint32_t y = (by * 4) + (t / 16);
                const std::size_t source = (((std::size_t{y} * kSize) + x) * 4) + (t % 4);
                totalError += std::abs(int{decoded.at(t)} - int{rgba[source]});
            }
        }
    }
    CHECK(totalError / static_cast<double>(rgba.size()) < 3.0);
}

TEST_CASE("opaque BC7 partitions stay correct when linked with BC6H and cooked in parallel") {
    // Near-constant 4x4 block reduced from Avocado. BC6H exports a different helper with the
    // same C++ signature as BC7's partition lookup; an out-of-line BC7 call must not bind to it.
    constexpr std::uint32_t kSize = 8;
    std::vector<std::uint8_t> rgba(std::size_t{kSize} * kSize * 4);
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const auto pixel = (std::size_t{y} * kSize) + x;
            const auto local = ((y % 4) * 4) + (x % 4);
            rgba[pixel * 4] = 255;
            rgba[(pixel * 4) + 1] = 228;
            rgba[(pixel * 4) + 2] =
                local == 4 || local == 8 || local == 9 || local == 12 || local == 13 ? 76 : 77;
            rgba[(pixel * 4) + 3] = 255;
        }
    }
    auto jobs = JobSystem::create({.workerCount = 2});
    REQUIRE(jobs.has_value());
    const auto serial =
        cooker::encodeRgba8(kSize, kSize, rgba, cooker::TextureRole::Color, nullptr);
    const auto parallel =
        cooker::encodeRgba8(kSize, kSize, rgba, cooker::TextureRole::Color, jobs->get());
    CHECK(serial.levels == parallel.levels);
    double error = 0.0;
    for (std::uint32_t by = 0; by < kSize / 4; ++by) {
        for (std::uint32_t bx = 0; bx < kSize / 4; ++bx) {
            std::array<unsigned char, 16> block{};
            std::array<unsigned char, 64> decoded{};
            const auto offset = ((std::size_t{by} * (kSize / 4)) + bx) * 16;
            std::memcpy(block.data(), &serial.levels.front()[offset], block.size());
            REQUIRE(DecompressBlockBC7(block.data(), decoded.data(), nullptr) == 0);
            for (std::uint32_t t = 0; t < 64; ++t) {
                const auto pixel = (std::size_t{(by * 4) + (t / 16)} * kSize) +
                                   (std::size_t{bx} * 4) + ((t / 4) % 4);
                error += std::abs(int{decoded[t]} - int{rgba[(pixel * 4) + (t % 4)]});
            }
        }
    }
    CHECK(error / static_cast<double>(rgba.size()) < 1.0);
}

TEST_CASE("BC6H encoding keeps HDR values within a few percent") {
    constexpr std::uint32_t kSize = 16;
    std::vector<float> rgb(std::size_t{kSize} * kSize * 3);
    // A smooth sky-like HDR ramp from 1 to ~20. BC6H interpolates in the half-float bit domain,
    // so a block spanning many stops loses more; real radiance varies slowly per block.
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            for (std::uint32_t c = 0; c < 3; ++c) {
                rgb[(((std::size_t{y} * kSize) + x) * 3) + c] =
                    (1.0F + (0.3F * static_cast<float>(x + y))) *
                    (1.0F + (0.5F * static_cast<float>(c)));
            }
        }
    }
    const runtime::Ktx2Image image = cooker::encodeRgbFloat(kSize, kSize, rgb, nullptr);
    CHECK(image.format == runtime::TextureFormat::Bc6hUfloat);
    REQUIRE(image.levels.size() == 5);
    double worst = 0.0;
    for (std::uint32_t by = 0; by < kSize / 4; ++by) {
        for (std::uint32_t bx = 0; bx < kSize / 4; ++bx) {
            std::array<unsigned char, 16> block{};
            const std::size_t offset = ((std::size_t{by} * (kSize / 4)) + bx) * 16;
            std::memcpy(block.data(), &image.levels.front()[offset], block.size());
            std::array<unsigned short, 48> decoded{};
            REQUIRE(DecompressBlockBC6(block.data(), decoded.data(), nullptr) == 0);
            for (std::uint32_t t = 0; t < 48; ++t) {
                const std::uint32_t x = (bx * 4) + ((t / 3) % 4);
                const std::uint32_t y = (by * 4) + (t / 12);
                const float expected = rgb[(((std::size_t{y} * kSize) + x) * 3) + (t % 3)];
                worst = std::max(worst,
                                 double{std::abs(fromHalf(decoded.at(t)) - expected) / expected});
            }
        }
    }
    CHECK(worst < 0.05);
}

TEST_CASE("glTF ingest bakes node transforms and materials") {
    const std::vector<std::byte> glb = triangleGlb();
    const Guid model = deriveGuid(Guid{}, "triangle");
    auto ingested = cooker::ingestGltf(glb, model);
    REQUIRE(ingested.has_value());
    REQUIRE(ingested->parts.size() == 1);
    const cooker::IngestedPart& part = ingested->parts.front();
    CHECK(part.indices == std::vector<std::uint32_t>{0, 1, 2});
    CHECK(part.vertices[2].position.y == doctest::Approx(3.0F)); // translation applied
    CHECK(part.guid == deriveGuid(model, "part/0"));
    REQUIRE(ingested->materials.size() == 1);
    CHECK(ingested->materials[0].metallic == doctest::Approx(0.5F));
    CHECK(ingested->materials[0].roughness == doctest::Approx(0.25F));
    CHECK(ingested->images.empty());

    CHECK_FALSE(cooker::ingestGltf(std::span(glb).first(40), model).has_value());
}

TEST_CASE("glTF ingest drops zero-area triangles") {
    const Guid model = deriveGuid(Guid{}, "degenerate");
    // A repeated index and the real triangle: only the latter survives.
    const std::array<std::uint32_t, 6> mixed{0, 0, 1, 0, 1, 2};
    auto ingested = cooker::ingestGltf(triangleGlb(kDefaultMaterial, {}, mixed), model);
    REQUIRE(ingested.has_value());
    REQUIRE(ingested->parts.size() == 1);
    CHECK(ingested->parts.front().indices == std::vector<std::uint32_t>{0, 1, 2});
    // A primitive with no area left contributes no part, so this file has no mesh to cook.
    const std::array<std::uint32_t, 3> flat{2, 2, 1};
    CHECK_FALSE(cooker::ingestGltf(triangleGlb(kDefaultMaterial, {}, flat), model).has_value());
}

TEST_CASE("glTF ingest gives a primitive without normals those of its triangles") {
    // A quad of two triangles at a right angle that share the edge from vertex 0 to 1.
    BinaryWriter bin;
    for (const float v : {0.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 0.0F, 1.0F}) {
        bin.f32(v);
    }
    for (const std::uint32_t index : {0U, 1U, 2U, 0U, 1U, 3U}) {
        bin.u32(index);
    }
    const auto model = cooker::ingestGltf(
        glbOf(R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],)"
              R"("nodes":[{"mesh":0}],"meshes":[{"primitives":[{"attributes":{"POSITION":0},)"
              R"("indices":1}]}],"buffers":[{"byteLength":72}],"bufferViews":[)"
              R"({"buffer":0,"byteLength":48},{"buffer":0,"byteOffset":48,"byteLength":24}],)"
              R"("accessors":[{"bufferView":0,"componentType":5126,"count":4,"type":"VEC3",)"
              R"("min":[0,0,0],"max":[1,1,1]},)"
              R"({"bufferView":1,"componentType":5125,"count":6,"type":"SCALAR"}]})",
              bin.view()),
        deriveGuid(Guid{}, "flat"));
    REQUIRE(model.has_value());
    const cooker::IngestedPart& part = model->parts.at(0);
    REQUIRE(part.vertices.size() == 6);
    CHECK(part.indices == std::vector<std::uint32_t>{0, 1, 2, 3, 4, 5});
    for (std::size_t i = 0; i < 6; ++i) {
        const gpu::Float3& n = part.vertices[i].normal;
        CHECK(n.x == 0.0F);
        CHECK(n.y == (i < 3 ? 0.0F : -1.0F));
        CHECK(n.z == (i < 3 ? 1.0F : 0.0F));
    }
}

TEST_CASE("glTF ingest reads alpha, volume and transmission material data") {
    const Guid model = deriveGuid(Guid{}, "glass");
    const std::vector<std::byte> glb = triangleGlb(
        R"({"alphaMode":"MASK","alphaCutoff":0.25,"doubleSided":true,"extensions":{)"
        R"("KHR_materials_ior":{"ior":1.33},"KHR_materials_transmission":)"
        R"({"transmissionFactor":0.9},"KHR_materials_volume":{"thicknessFactor":0.02,)"
        R"("attenuationDistance":0.5,"attenuationColor":[0.9,0.8,0.7]},)"
        R"("KHR_materials_dispersion":{"dispersion":0.4},"KHR_materials_specular":)"
        R"({"specularColorFactor":[0.5,0.6,0.7]}}})",
        R"("extensionsUsed":["KHR_materials_ior","KHR_materials_transmission",)"
        R"("KHR_materials_volume","KHR_materials_dispersion","KHR_materials_specular"],)");
    auto ingested = cooker::ingestGltf(glb, model);
    REQUIRE(ingested.has_value());
    REQUIRE(ingested->materials.size() == 1);
    const runtime::cooked::Material& m = ingested->materials[0];
    CHECK((m.alphaMode == runtime::cooked::AlphaMode::Mask));
    CHECK(m.alphaCutoff == doctest::Approx(0.25F));
    CHECK(m.doubleSided == 1U);
    CHECK(m.ior == doctest::Approx(1.33F));
    CHECK(m.transmission == doctest::Approx(0.9F));
    CHECK(m.thickness == doctest::Approx(0.02F));
    CHECK(m.attenuationDistance == doctest::Approx(0.5F));
    CHECK(m.attenuationColor.y == doctest::Approx(0.8F));
    CHECK(m.dispersion == doctest::Approx(0.4F));
    CHECK(m.specularColor.z == doctest::Approx(0.7F));

    // Defaults: opaque, single-sided, infinite attenuation distance encoded as 0.
    auto plain = cooker::ingestGltf(triangleGlb(), model);
    REQUIRE(plain.has_value());
    CHECK((plain->materials[0].alphaMode == runtime::cooked::AlphaMode::Opaque));
    CHECK(plain->materials[0].ior == doctest::Approx(1.5F));
    CHECK(plain->materials[0].attenuationDistance == 0.0F);
}

TEST_CASE("glTF ingest reads the layered-lobe material extensions") {
    const Guid model = deriveGuid(Guid{}, "layered");
    const std::vector<std::byte> glb = triangleGlb(
        R"({"extensions":{"KHR_materials_clearcoat":{"clearcoatFactor":0.8,)"
        R"("clearcoatRoughnessFactor":0.1},"KHR_materials_sheen":{"sheenColorFactor":[0.2,0.3,0.4],)"
        R"("sheenRoughnessFactor":0.6},"KHR_materials_anisotropy":{"anisotropyStrength":0.7,)"
        R"("anisotropyRotation":1.5},"KHR_materials_iridescence":{"iridescenceFactor":0.9,)"
        R"("iridescenceIor":1.4,"iridescenceThicknessMaximum":500},)"
        R"("KHR_materials_diffuse_transmission":{"diffuseTransmissionFactor":0.3,)"
        R"("diffuseTransmissionColorFactor":[0.5,1.0,0.25]}}})",
        R"("extensionsUsed":["KHR_materials_clearcoat","KHR_materials_sheen",)"
        R"("KHR_materials_anisotropy","KHR_materials_iridescence",)"
        R"("KHR_materials_diffuse_transmission"],"extensionsRequired":["KHR_materials_clearcoat"],)");
    auto ingested = cooker::ingestGltf(glb, model);
    REQUIRE(ingested.has_value());
    REQUIRE(ingested->materials.size() == 1);
    const runtime::cooked::Material& m = ingested->materials[0];
    CHECK(m.clearcoat == doctest::Approx(0.8F));
    CHECK(m.clearcoatRoughness == doctest::Approx(0.1F));
    CHECK(m.clearcoatNormalScale == doctest::Approx(1.0F));
    CHECK(m.sheenColor.y == doctest::Approx(0.3F));
    CHECK(m.sheenRoughness == doctest::Approx(0.6F));
    CHECK(m.anisotropyStrength == doctest::Approx(0.7F));
    CHECK(m.anisotropyRotation == doctest::Approx(1.5F));
    CHECK(m.iridescence == doctest::Approx(0.9F));
    CHECK(m.iridescenceIor == doctest::Approx(1.4F));
    CHECK(m.iridescenceThicknessMin == doctest::Approx(100.0F)); // glTF default
    CHECK(m.iridescenceThicknessMax == doctest::Approx(500.0F));
    CHECK(m.diffuseTransmission == doctest::Approx(0.3F));
    CHECK(m.diffuseTransmissionColor.z == doctest::Approx(0.25F));
    CHECK(m.clearcoatTexture.isNull());

    // Without the extensions every layer stays off.
    auto plain = cooker::ingestGltf(triangleGlb(), model);
    REQUIRE(plain.has_value());
    const runtime::cooked::Material& p = plain->materials[0];
    CHECK(p.clearcoat == 0.0F);
    CHECK(p.sheenColor.x == 0.0F);
    CHECK(p.iridescence == 0.0F);
    CHECK(p.diffuseTransmission == 0.0F);
    CHECK(p.diffuseTransmissionColor.x == doctest::Approx(1.0F));
}

namespace {

/// A glTF (JSON, embedded buffer) whose mesh 0 is one triangle; `head` supplies the scene,
/// scenes, nodes and materials members.
[[nodiscard]] std::vector<std::byte> triangleGltf(std::string_view head) {
    std::string json = R"({"asset":{"version":"2.0"},)";
    json += head;
    json +=
        R"(,"meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":1},"indices":2,)"
        R"("material":0}]}],"buffers":[{"byteLength":84,"uri":"data:application/)"
        R"(octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAAAAAAAAIA/)"
        R"(AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAEAAAACAAAA"}],)"
        R"("bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},)"
        R"({"buffer":0,"byteOffset":36,"byteLength":36},)"
        R"({"buffer":0,"byteOffset":72,"byteLength":12}],)"
        R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3",)"
        R"("min":[0,0,0],"max":[1,2,0]},)"
        R"({"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"},)"
        R"({"bufferView":2,"componentType":5125,"count":3,"type":"SCALAR"}]})";
    const std::span bytes = std::as_bytes(std::span(json));
    return {bytes.begin(), bytes.end()};
}

} // namespace

TEST_CASE("glTF ingest cooks only the selected scene and never substitutes UV sets") {
    const Guid model = deriveGuid(Guid{}, "scenes");
    constexpr std::string_view kNodes = R"("nodes":[{"mesh":0},{"mesh":0,"children":[2]},)"
                                        R"({"mesh":0}],"materials":[{}])";
    // The default scene holds node 0; the alternate holds node 1 and its child.
    const auto chosen = cooker::ingestGltf(
        triangleGltf(
            std::format(R"("scene":1,"scenes":[{{"nodes":[0]}},{{"nodes":[1]}}],{})", kNodes)),
        model);
    REQUIRE(chosen.has_value());
    CHECK(chosen->parts.size() == 2);
    const auto single = cooker::ingestGltf(
        triangleGltf(std::format(R"("scenes":[{{"nodes":[0]}}],{})", kNodes)), model);
    REQUIRE(single.has_value());
    CHECK(single->parts.size() == 1);
    const auto ambiguous = cooker::ingestGltf(
        triangleGltf(std::format(R"("scenes":[{{"nodes":[0]}},{{"nodes":[1]}}],{})", kNodes)),
        model);
    REQUIRE_FALSE(ambiguous.has_value());
    CHECK(ambiguous.error().message.contains("default scene"));

    const auto uv1 = cooker::ingestGltf(
        triangleGltf(R"("scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],)"
                     R"("images":[{"uri":"data:image/png;base64,"}],"textures":[{"source":0}],)"
                     R"("materials":[{"pbrMetallicRoughness":{"baseColorTexture":{"index":0,)"
                     R"("texCoord":1}}}])"),
        model);
    REQUIRE_FALSE(uv1.has_value());
    CHECK(uv1.error().message.contains("TEXCOORD_1"));
}

TEST_CASE("glTF ingest rejects files that require unsupported extensions") {
    const Guid model = deriveGuid(Guid{}, "required");
    const std::vector<std::byte> glb =
        triangleGlb(kDefaultMaterial, R"("extensionsUsed":["KHR_materials_unlit"],)"
                                      R"("extensionsRequired":["KHR_materials_unlit"],)");
    auto ingested = cooker::ingestGltf(glb, model);
    REQUIRE_FALSE(ingested.has_value());
    CHECK((ingested.error().code == ErrorCode::Unsupported));
}

TEST_CASE("cooking is incremental and content addressed") {
    const TempDir root("cooker-test");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    const Guid box = deriveGuid(Guid{}, "box");
    const Guid tile = deriveGuid(Guid{}, "tile");
    const Guid scene = deriveGuid(Guid{}, "scene");
    const Guid triangle = deriveGuid(Guid{}, "triangle");

    writeText(
        source / "box.procmesh.json",
        R"({"shape": "box", "material": {"baseColor": [0.5, 0.5, 0.5, 1], "roughness": 0.4}})");
    writeText(source / "box.procmesh.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(box)));
    const std::vector<std::byte> png = pngOf(8);
    std::filesystem::create_directories(source / "textures");
    REQUIRE(platform::writeFileAtomic(source / "textures/tile.png", png).has_value());
    writeText(source / "textures/tile.png.meta.json",
              std::format(R"({{"guid": "{}", "role": "color"}})", toString(tile)));
    writeText(source / "room.scene.json",
              std::format(R"({{"schema_version": 2, "entities": [{{"id": 1, "components": )"
                          R"({{"Name": {{"value": "box"}}, "Model": {{"asset": "{}"}}}}}}]}})",
                          toString(box)));
    writeText(source / "room.scene.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(scene)));
    // A meta naming a `source` on the search path (large content kept out of the tree).
    const std::filesystem::path external = root.path() / "external";
    std::filesystem::create_directories(external);
    REQUIRE(platform::writeFileAtomic(external / "triangle.glb", triangleGlb()).has_value());
    writeText(source / "models/triangle.meta.json",
              std::format(R"({{"guid": "{}", "source": "triangle.glb"}})", toString(triangle)));

    {
        auto cooker =
            cooker::Cooker::open({.sourceRoot = source, .outDir = out, .searchPaths = {external}});
        REQUIRE(cooker.has_value());
        auto stats = cooker->cookAll();
        REQUIRE(stats.has_value());
        CHECK(stats->misses == 4);
        CHECK(stats->hits == 0);
        CHECK(stats->failed == 0);
    }
    runtime::Manifest manifest = readManifestAt(out);
    // box model + mesh, tile texture, scene, triangle model + mesh.
    REQUIRE(manifest.entries.size() == 6);
    CHECK(std::ranges::is_sorted(manifest.entries, {}, &runtime::cooked::ManifestEntry::guid));
    const runtime::cooked::ManifestEntry* sceneEntry = manifest.find(scene);
    REQUIRE(sceneEntry != nullptr);
    CHECK(sceneEntry->type == runtime::cooked::AssetType::Scene);
    CHECK(std::ranges::equal(manifest.dependenciesOf(*sceneEntry), std::array{box}));
    const runtime::cooked::ManifestEntry* boxEntry = manifest.find(box);
    REQUIRE(boxEntry != nullptr);
    CHECK(std::ranges::equal(manifest.dependenciesOf(*boxEntry),
                             std::array{deriveGuid(box, "part/0")}));
    auto boxBytes = platform::readFile(out / runtime::Manifest::pathOf(*boxEntry));
    REQUIRE(boxBytes.has_value());
    CHECK(hash128(*boxBytes) == Hash128{boxEntry->contentHash[0], boxEntry->contentHash[1]});
    auto boxModel = runtime::readCookedModel(*boxBytes);
    REQUIRE(boxModel.has_value());
    CHECK(boxModel->materials.front().roughness == doctest::Approx(0.4F));
    auto sceneBytes = platform::readFile(out / runtime::Manifest::pathOf(*sceneEntry));
    REQUIRE(sceneBytes.has_value());
    CHECK(runtime::readCookedScene(*sceneBytes).has_value());
    const runtime::cooked::ManifestEntry* tileEntry = manifest.find(tile);
    REQUIRE(tileEntry != nullptr);
    auto tileBytes = platform::readFile(out / runtime::Manifest::pathOf(*tileEntry));
    REQUIRE(tileBytes.has_value());
    auto tileImage = runtime::readKtx2(*tileBytes);
    REQUIRE(tileImage.has_value());
    CHECK(tileImage->format == runtime::TextureFormat::Bc7Srgb);
    CHECK(tileImage->levels.size() == 4);

    // Nothing changed: every source is a cache hit and nothing is rewritten.
    {
        auto cooker =
            cooker::Cooker::open({.sourceRoot = source, .outDir = out, .searchPaths = {external}});
        REQUIRE(cooker.has_value());
        auto stats = cooker->cookAll();
        REQUIRE(stats.has_value());
        CHECK(stats->hits == 4);
        CHECK(stats->misses == 0);
        CHECK(stats->written == 0);
    }

    // A previous cooker version must not reuse outputs from a defective encoder.
    auto oldDatabase = platform::readFile(out / "cookdb.bin");
    REQUIRE(oldDatabase.has_value());
    const auto oldVersion = std::bit_cast<std::array<std::byte, 4>>(cooker::kCookerVersion - 1);
    std::ranges::copy(oldVersion, oldDatabase->begin() + 4); // Version follows the u32 magic.
    REQUIRE(platform::writeFileAtomic(out / "cookdb.bin", *oldDatabase).has_value());
    {
        auto cooker =
            cooker::Cooker::open({.sourceRoot = source, .outDir = out, .searchPaths = {external}});
        REQUIRE(cooker.has_value());
        const auto stats = cooker->cookAll();
        REQUIRE(stats.has_value());
        CHECK(stats->hits == 0);
        CHECK(stats->misses == 4);
        CHECK(stats->failed == 0);
    }

    // Editing one source re-cooks only it; its old artifact is collected.
    const std::string oldBoxPath(runtime::Manifest::pathOf(*boxEntry));
    writeText(source / "box.procmesh.json", R"({"shape": "box", "material": {"roughness": 0.9}})");
    // The external model is missing from this run's search path: it fails and keeps its output.
    cooker::CookStats stats = cook(source, out);
    CHECK(stats.misses == 1);
    CHECK(stats.hits == 2);
    CHECK(stats.failed == 1);
    CHECK(stats.written == 1); // The box mesh is unchanged and deduplicated by content.
    CHECK_FALSE(std::filesystem::exists(out / oldBoxPath));
    manifest = readManifestAt(out);
    CHECK(manifest.entries.size() == 6);

    // Deleting a meta removes its artifacts from the manifest.
    std::filesystem::remove(source / "textures/tile.png.meta.json");
    stats = cook(source, out);
    CHECK(stats.removed == 1);
    manifest = readManifestAt(out);
    CHECK(manifest.find(tile) == nullptr);
    CHECK(manifest.entries.size() == 5);

    // A corrupted cook database only costs a full re-cook.
    REQUIRE(platform::writeFileAtomic(out / "cookdb.bin", std::array{std::byte{1}}).has_value());
    stats = cook(source, out);
    CHECK(stats.hits == 0);
    CHECK(stats.misses == 2);
}

TEST_CASE("a model depends on the textures of every material slot") {
    using runtime::cooked::Material;
    struct Case {
        std::string_view name;
        std::string_view material;
        std::string_view extensions; ///< extensionsUsed entries.
        std::vector<Guid Material::*> slots;
    };
    const std::array cases{
        Case{.name = "base-color",
             .material = R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0}}})",
             .slots = {&Material::baseColor}},
        Case{.name = "clearcoat",
             .material = R"({"extensions":{"KHR_materials_clearcoat":{"clearcoatFactor":1,)"
                         R"("clearcoatTexture":{"index":0}}}})",
             .extensions = R"("KHR_materials_clearcoat")",
             .slots = {&Material::clearcoatTexture}},
        Case{.name = "clearcoat-normal",
             .material = R"({"extensions":{"KHR_materials_clearcoat":{"clearcoatFactor":1,)"
                         R"("clearcoatNormalTexture":{"index":0}}}})",
             .extensions = R"("KHR_materials_clearcoat")",
             .slots = {&Material::clearcoatNormalTexture}},
        // Two color slots of one image share a texture GUID; the model lists it once.
        Case{.name = "shared",
             .material = R"({"extensions":{"KHR_materials_sheen":{"sheenColorFactor":[1,1,1],)"
                         R"("sheenColorTexture":{"index":0}},"KHR_materials_diffuse_transmission")"
                         R"(:{"diffuseTransmissionFactor":1,)"
                         R"("diffuseTransmissionColorTexture":{"index":0}}}})",
             .extensions = R"("KHR_materials_sheen","KHR_materials_diffuse_transmission")",
             .slots = {&Material::sheenColorTexture, &Material::diffuseTransmissionColorTexture}},
    };
    for (const Case& c : cases) {
        CAPTURE(c.name);
        const TempDir root(std::format("cooker-deps-{}", c.name));
        const std::filesystem::path source = root.path() / "source";
        const std::filesystem::path out = root.path() / "out";
        const Guid model = deriveGuid(Guid{}, c.name);
        const std::string extra = c.extensions.empty()
                                      ? std::string{}
                                      : std::format(R"("extensionsUsed":[{}],)", c.extensions);
        const auto writeModel = [&](std::uint32_t size) {
            REQUIRE(platform::writeFileAtomic(source / "model.glb",
                                              triangleGlb(c.material, extra,
                                                          std::array<std::uint32_t, 3>{0, 1, 2},
                                                          pngOf(size)))
                        .has_value());
        };
        std::filesystem::create_directories(source);
        writeModel(4);
        writeText(source / "model.glb.meta.json",
                  std::format(R"({{"guid": "{}"}})", toString(model)));
        REQUIRE(cook(source, out).misses == 1);

        const auto texturesOf = [&](const runtime::Manifest& manifest) {
            const runtime::cooked::ManifestEntry* entry = manifest.find(model);
            REQUIRE(entry != nullptr);
            auto bytes = platform::readFile(out / runtime::Manifest::pathOf(*entry));
            REQUIRE(bytes.has_value());
            auto cooked = runtime::readCookedModel(*bytes);
            REQUIRE(cooked.has_value());
            std::vector<Guid> textures;
            for (Guid Material::* const slot : c.slots) {
                const Guid texture = cooked->materials.front().*slot;
                REQUIRE_FALSE(texture.isNull());
                if (!std::ranges::contains(textures, texture)) {
                    textures.push_back(texture);
                }
            }
            for (const Guid& texture : textures) {
                CHECK(std::ranges::count(manifest.dependenciesOf(*entry), texture) == 1);
            }
            return textures;
        };
        runtime::Manifest manifest = readManifestAt(out);
        const std::vector<Guid> textures = texturesOf(manifest);
        CHECK(textures.size() == (c.name == "shared" ? 1U : c.slots.size()));
        const runtime::cooked::ManifestEntry* image = manifest.find(textures.front());
        REQUIRE(image != nullptr);
        const Hash128 before{image->contentHash[0], image->contentHash[1]};

        CHECK(cook(source, out).misses == 0); // A no-op recook.
        // The image GUID stays; its content hash changes, so the model's version changes too.
        writeModel(8);
        CHECK(cook(source, out).misses == 1);
        manifest = readManifestAt(out);
        CHECK(texturesOf(manifest) == textures);
        image = manifest.find(textures.front());
        REQUIRE(image != nullptr);
        CHECK(Hash128{image->contentHash[0], image->contentHash[1]} != before);
    }
}

TEST_CASE("damaged artifacts are cooked again") {
    const TempDir root("cooker-damage");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    const Guid tile = deriveGuid(Guid{}, "damage-tile");
    std::filesystem::create_directories(source);
    REQUIRE(platform::writeFileAtomic(source / "tile.png", pngOf(8)).has_value());
    writeText(source / "tile.png.meta.json", std::format(R"({{"guid": "{}"}})", toString(tile)));
    REQUIRE(cook(source, out).misses == 1);
    const runtime::Manifest manifest = readManifestAt(out);
    const runtime::cooked::ManifestEntry* entry = manifest.find(tile);
    REQUIRE(entry != nullptr);
    const std::filesystem::path artifact = out / runtime::Manifest::pathOf(*entry);
    const auto original = platform::readFile(artifact);
    REQUIRE(original.has_value());
    const auto cookWith = [&](bool verify) {
        auto cooker =
            cooker::Cooker::open({.sourceRoot = source, .outDir = out, .verifyArtifacts = verify});
        REQUIRE(cooker.has_value());
        auto stats = cooker->cookAll();
        REQUIRE(stats.has_value());
        return *stats;
    };

    // A truncated artifact fails the size check of a cache hit; the recook rewrites it.
    REQUIRE(platform::writeFileAtomic(artifact, std::span(*original).first(original->size() / 2))
                .has_value());
    cooker::CookStats stats = cookWith(false);
    CHECK(stats.misses == 1);
    CHECK(stats.written == 1);
    CHECK(platform::readFile(artifact).value_or(std::vector<std::byte>{}) == *original);

    // Same-length damage passes the size check; --verify finds and repairs it.
    std::vector<std::byte> flipped = *original;
    flipped.back() ^= std::byte{0xFF};
    REQUIRE(platform::writeFileAtomic(artifact, flipped).has_value());
    CHECK(cookWith(false).misses == 0);
    stats = cookWith(true);
    CHECK(stats.misses == 1);
    CHECK(platform::readFile(artifact).value_or(std::vector<std::byte>{}) == *original);
    CHECK(cookWith(true).misses == 0); // Intact artifacts stay hits.
}

TEST_CASE("cook errors name the source") {
    const TempDir root("cooker-errors");
    writeText(root.path() / "src/a.procmesh.json", R"({"shape": "torus"})");
    writeText(root.path() / "src/a.procmesh.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(deriveGuid(Guid{}, "a"))));
    writeText(root.path() / "src/b.procmesh.json", R"({"shape": "panel"})");
    writeText(root.path() / "src/b.procmesh.json.meta.json", R"({"guid": "nope"})");
    // Two sources claiming one GUID cannot be published.
    writeText(root.path() / "dup/c.procmesh.json", R"({"shape": "panel"})");
    writeText(root.path() / "dup/c.procmesh.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(deriveGuid(Guid{}, "c"))));
    writeText(root.path() / "dup/d.procmesh.json", R"({"shape": "plane"})");
    writeText(root.path() / "dup/d.procmesh.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(deriveGuid(Guid{}, "c"))));

    const cooker::CookStats stats = cook(root.path() / "src", root.path() / "out");
    CHECK(stats.failed == 2);
    CHECK(stats.misses == 0);
    auto cooker =
        cooker::Cooker::open({.sourceRoot = root.path() / "dup", .outDir = root.path() / "out2"});
    REQUIRE(cooker.has_value());
    auto duplicate = cooker->cookAll();
    REQUIRE_FALSE(duplicate.has_value());
    CHECK(duplicate.error().message.find("produced by both") != std::string::npos);
}

TEST_CASE("typos and wrongly typed values in metas and recipes fail the cook") {
    const TempDir root("cooker-strict");
    const auto meta = [&](const std::string& file, const char* name) {
        writeText(root.path() / "src" / (file + ".meta.json"),
                  std::format(R"({{"guid": "{}"}})", toString(deriveGuid(Guid{}, name))));
    };
    // Each recipe would silently cook with a default if parsing were lenient.
    writeText(root.path() / "src/a.procmesh.json", R"({"shape": "box", "mn": [0, 0, 0]})");
    meta("a.procmesh.json", "a");
    writeText(root.path() / "src/b.procmesh.json", R"({"shape": "plane", "size": "2"})");
    meta("b.procmesh.json", "b");
    writeText(root.path() / "src/c.procmesh.json",
              R"({"shape": "panel", "material": {"roughness": 0.5, "metalic": 1}})");
    meta("c.procmesh.json", "c");
    writeText(root.path() / "src/d.procmesh.json",
              R"({"shape": "box", "material": {"baseColor": [1, 1, 1]}})");
    meta("d.procmesh.json", "d");
    writeText(root.path() / "src/e.procmesh.json", R"({"shape": "panel"})");
    writeText(root.path() / "src/e.procmesh.json.meta.json",
              std::format(R"({{"guid": "{}", "rol": "data"}})", toString(deriveGuid(Guid{}, "e"))));
    // The valid baseline still cooks.
    writeText(root.path() / "src/f.procmesh.json", R"({"shape": "panel"})");
    meta("f.procmesh.json", "f");

    const cooker::CookStats stats = cook(root.path() / "src", root.path() / "out");
    CHECK(stats.failed == 5);
    CHECK(stats.misses == 1);
}

TEST_CASE("procedural materials take every extended factor and reject out-of-range values") {
    const ScratchDir root("cooker-procmat");
    const std::filesystem::path source = root.path() / "src";
    const std::filesystem::path out = root.path() / "out";
    const Guid glass = deriveGuid(Guid{}, "glass");
    writeText(source / "glass.procmesh.json",
              R"({"shape": "sphere", "material": {"baseColor": [1, 1, 1, 1], "metallic": 0,
                  "roughness": 0.05, "transmission": 1, "ior": 1.5, "thickness": 0.2,
                  "attenuationDistance": 0.5, "attenuationColor": [0.9, 0.6, 0.3],
                  "dispersion": 0.2, "clearcoat": 0.5, "clearcoatRoughness": 0.1,
                  "sheenColor": [0.2, 0.2, 0.2], "sheenRoughness": 0.4,
                  "anisotropyStrength": 0.6, "anisotropyRotation": 1.0, "iridescence": 0.3,
                  "iridescenceIor": 1.3, "iridescenceThicknessMin": 200,
                  "iridescenceThicknessMax": 500, "diffuseTransmission": 0.25,
                  "diffuseTransmissionColor": [1, 0.5, 0.5], "specular": 0.8,
                  "specularColor": [1, 0.9, 0.8], "doubleSided": 1,
                  "waveSlope": 0.05, "waveLength": 0.8}})");
    writeText(source / "glass.procmesh.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(glass)));
    // Each recipe breaks one range.
    const std::array bad{R"({"metallic": 1.5})",
                         R"({"baseColor": [1, 1, 1, -0.1]})",
                         R"({"ior": 0.9})",
                         R"({"transmission": 2})",
                         R"({"thickness": -1})",
                         R"({"iridescenceThicknessMin": 600})",
                         R"({"doubleSided": 0.5})",
                         R"({"sheenColor": [2, 0, 0]})",
                         R"({"emissive": [-1, 0, 0]})",
                         R"({"waveSlope": 1.5})",
                         R"({"waveLength": 0})",
                         R"({"clearcoatRoughnes": 0.1})"};
    for (std::size_t i = 0; i < bad.size(); ++i) {
        const std::string name = std::format("bad{}", i);
        writeText(source / (name + ".procmesh.json"),
                  std::format(R"({{"shape": "panel", "material": {}}})", bad.at(i)));
        writeText(source / (name + ".procmesh.json.meta.json"),
                  std::format(R"({{"guid": "{}"}})", toString(deriveGuid(Guid{}, name))));
    }
    const cooker::CookStats stats = cook(source, out);
    CHECK(stats.failed == bad.size());
    CHECK(stats.misses == 1);

    const runtime::Manifest manifest = readManifestAt(out);
    const runtime::cooked::ManifestEntry* entry = manifest.find(glass);
    REQUIRE(entry != nullptr);
    auto bytes = platform::readFile(out / runtime::Manifest::pathOf(*entry));
    REQUIRE(bytes.has_value());
    auto model = runtime::readCookedModel(*bytes);
    REQUIRE(model.has_value());
    const runtime::cooked::Material& m = model->materials.front();
    CHECK(m.transmission == doctest::Approx(1.0F));
    CHECK(m.ior == doctest::Approx(1.5F));
    CHECK(m.attenuationColor.y == doctest::Approx(0.6F));
    CHECK(m.dispersion == doctest::Approx(0.2F));
    CHECK(m.clearcoat == doctest::Approx(0.5F));
    CHECK(m.sheenRoughness == doctest::Approx(0.4F));
    CHECK(m.anisotropyRotation == doctest::Approx(1.0F));
    CHECK(m.iridescenceThicknessMax == doctest::Approx(500.0F));
    CHECK(m.diffuseTransmissionColor.y == doctest::Approx(0.5F));
    CHECK(m.specularColor.z == doctest::Approx(0.8F));
    CHECK(m.doubleSided == 1U);
    CHECK(m.waveSlope == doctest::Approx(0.05F));
    CHECK(m.waveLength == doctest::Approx(0.8F));
}

TEST_CASE("procedural box, plane and room reject degenerate or non-positive sizes") {
    const ScratchDir root("cooker-procmesh-bounds");
    const std::filesystem::path source = root.path() / "src";
    const std::filesystem::path out = root.path() / "out";
    const std::array bad{
        R"({"shape": "box", "min": [1, 0, 0], "max": [1, 1, 1]})",
        R"({"shape": "box", "min": [2, 0, 0], "max": [1, 1, 1]})",
        R"({"shape": "plane", "size": 0})",
        R"({"shape": "plane", "size": -2})",
        R"({"shape": "room", "interior": [0, 3, 8]})",
        R"({"shape": "room", "interior": [6, -1, 8]})",
        R"({"shape": "room", "wallThickness": 0})",
        R"({"shape": "room", "windowSize": [0, 1]})",
        R"({"shape": "room", "windowSize": [7, 1]})",
        R"({"shape": "room", "windowSill": -0.1})",
        R"({"shape": "room", "windowSill": 2.5, "windowSize": [2, 1]})",
    };
    for (std::size_t i = 0; i < bad.size(); ++i) {
        const std::string name = std::format("bad{}", i);
        writeText(source / (name + ".procmesh.json"), bad.at(i));
        writeText(source / (name + ".procmesh.json.meta.json"),
                  std::format(R"({{"guid": "{}"}})", toString(deriveGuid(Guid{}, name))));
    }
    writeText(source / "ok_room.procmesh.json", R"({"shape": "room"})");
    writeText(source / "ok_room.procmesh.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(deriveGuid(Guid{}, "ok_room"))));
    const cooker::CookStats stats = cook(source, out);
    CHECK(stats.failed == bad.size());
    CHECK(stats.misses == 1);
}

TEST_CASE("glTF ingest fails on triangle strips/fans and skips points/lines") {
    const auto makeGlb = [](int mode, bool includeTriangle) {
        BinaryWriter bin;
        for (const float v : {0.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 0.0F, 1.0F, 0.0F}) {
            bin.f32(v);
        }
        std::string primitives =
            std::format(R"({{"attributes":{{"POSITION":0}},"mode":{}}})", mode);
        if (includeTriangle) {
            primitives += R"(,{"attributes":{"POSITION":0},"mode":4})";
        }
        const std::string json = std::format(
            R"({{"asset":{{"version":"2.0"}},"scene":0,"scenes":[{{"nodes":[0]}}],)"
            R"("nodes":[{{"name":"mesh","mesh":0}}],)"
            R"("meshes":[{{"primitives":[{}]}}],)"
            R"("buffers":[{{"byteLength":{}}}],)"
            R"("bufferViews":[{{"buffer":0,"byteOffset":0,"byteLength":36}}],)"
            R"("accessors":[{{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"}}]}})",
            primitives, bin.size());
        return glbOf(json, bin.take());
    };
    const Guid id = deriveGuid(Guid{}, "prim-mode");
    const auto strip = cooker::ingestGltf(makeGlb(5, true), id);
    REQUIRE_FALSE(strip.has_value());
    CHECK(strip.error().message.contains("strip"));
    const auto fan = cooker::ingestGltf(makeGlb(6, true), id);
    REQUIRE_FALSE(fan.has_value());
    CHECK(fan.error().message.contains("fan"));

    for (const int mode : {0, 1, 2, 3}) { // points, lines, line_loop, line_strip
        const auto ok = cooker::ingestGltf(makeGlb(mode, true), id);
        REQUIRE(ok.has_value());
        CHECK(ok->parts.size() == 1);
    }
}

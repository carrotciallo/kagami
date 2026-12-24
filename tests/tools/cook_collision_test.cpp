// SPDX-License-Identifier: Apache-2.0
// Collider and physics material cooking (docs/physics.md §3, gate P-cook of §9).

#include "cooker_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/cooked_collision.hpp>
#include <kagami/runtime/manifest.hpp>
#include <kagami/runtime/simulation_library.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <numbers>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kagami;
using namespace kagami::test;
using runtime::cooked::AssetType;

const Guid kModel = deriveGuid(Guid{}, "crate");
const Guid kWood = deriveGuid(Guid{}, "wood");

/// A GLB of unit cubes about the origin. Mesh 0 has the material "wood", mesh 1 "ice", and mesh 2
/// one cube of each. `nodes` are the members of the node array; the scene holds the first `roots`.
std::vector<std::byte> cubesGlb(std::string_view nodes, int roots) {
    BinaryWriter bin;
    for (int pass = 0; pass < 2; ++pass) { // POSITION, then NORMAL.
        const float half = pass == 0 ? 0.5F : std::numbers::inv_sqrt3_v<float>;
        for (std::uint32_t i = 0; i < 8; ++i) {
            bin.f32((i & 1U) != 0 ? half : -half);
            bin.f32((i & 2U) != 0 ? half : -half);
            bin.f32((i & 4U) != 0 ? half : -half);
        }
    }
    for (const std::uint32_t index :
         {0U, 4U, 6U, 0U, 6U, 2U, 1U, 3U, 7U, 1U, 7U, 5U, 0U, 1U, 5U, 0U, 5U, 4U,
          2U, 6U, 7U, 2U, 7U, 3U, 0U, 2U, 3U, 0U, 3U, 1U, 4U, 5U, 7U, 4U, 7U, 6U}) {
        bin.u32(index);
    }
    std::string scene;
    for (int i = 0; i < roots; ++i) {
        scene += std::format("{}{}", i == 0 ? "" : ",", i);
    }
    const auto cube = [](int material) {
        return std::format(
            R"({{"attributes":{{"POSITION":0,"NORMAL":1}},"indices":2,"material":{}}})", material);
    };
    std::string json = std::format(
        R"({{"asset":{{"version":"2.0"}},"scene":0,"scenes":[{{"nodes":[{}]}}],"nodes":[{}],)"
        R"("materials":[{{"name":"wood"}},{{"name":"ice"}}],)"
        R"("meshes":[{{"primitives":[{}]}},{{"primitives":[{}]}},{{"primitives":[{},{}]}}],)"
        R"("buffers":[{{"byteLength":{}}}],"bufferViews":[{{"buffer":0,"byteLength":96}},)"
        R"({{"buffer":0,"byteOffset":96,"byteLength":96}},)"
        R"({{"buffer":0,"byteOffset":192,"byteLength":144}}],"accessors":[)"
        R"({{"bufferView":0,"componentType":5126,"count":8,"type":"VEC3",)"
        R"("min":[-0.5,-0.5,-0.5],"max":[0.5,0.5,0.5]}},)"
        R"({{"bufferView":1,"componentType":5126,"count":8,"type":"VEC3"}},)"
        R"({{"bufferView":2,"componentType":5125,"count":36,"type":"SCALAR"}}]}})",
        scene, nodes, cube(0), cube(1), cube(0), cube(1), bin.size());
    while (json.size() % 4 != 0) {
        json.push_back(' ');
    }
    BinaryWriter glb;
    glb.u32(0x46546C67); // "glTF"
    glb.u32(2);
    glb.u32(static_cast<std::uint32_t>(12 + 8 + json.size() + 8 + bin.size()));
    glb.u32(static_cast<std::uint32_t>(json.size()));
    glb.u32(0x4E4F534A); // "JSON"
    glb.bytes(std::as_bytes(std::span(json.data(), json.size())));
    glb.u32(static_cast<std::uint32_t>(bin.size()));
    glb.u32(0x004E4942); // "BIN\0"
    glb.bytes(bin.view());
    return glb.take();
}

/// The render cube, then two separate collision cubes: x in [1, 2], and x in [-4, -2] mirrored.
constexpr std::string_view kCrateNodes =
    R"({"name":"crate","mesh":0},)"
    R"({"name":"COL_right","mesh":0,"translation":[1.5,0,0]},)"
    R"({"name":"COL_left","mesh":1,"translation":[-3,0,0],"scale":[-2,1,1]})";

/// Writes a model source with the "collision" object `collision` in its meta.
void writeModel(const std::filesystem::path& source, std::string_view collision,
                std::string_view nodes = kCrateNodes, int roots = 3) {
    std::filesystem::create_directories(source);
    REQUIRE(platform::writeFileAtomic(source / "crate.glb", cubesGlb(nodes, roots)).has_value());
    writeText(source / "crate.glb.meta.json",
              std::format(R"({{"guid":"{}","collision":{}}})", toString(kModel), collision));
}

void writePhysicsMaterial(const std::filesystem::path& source, std::string_view json) {
    writeText(source / "wood.physmat.json", json);
    writeText(source / "wood.physmat.json.meta.json",
              std::format(R"({{"guid":"{}"}})", toString(kWood)));
}

/// The bytes of the artifact `guid`.
std::vector<std::byte> artifact(const std::filesystem::path& out, const Guid& guid,
                                AssetType type) {
    const runtime::Manifest manifest = readManifestAt(out);
    const runtime::cooked::ManifestEntry* entry = manifest.find(guid);
    REQUIRE(entry != nullptr);
    auto bytes = runtime::readArtifact(out, *entry, type);
    REQUIRE(bytes.has_value());
    return std::move(*bytes);
}

} // namespace

TEST_CASE("P-cook: colliders cook to the same bytes twice, and unchanged sources stay cached") {
    for (const std::string_view mode : {"mesh", "hull", "compound"}) {
        CAPTURE(mode);
        const ScratchDir root("cook-collision");
        const std::filesystem::path source = root.path() / "source";
        writeModel(source, std::format(R"({{"mode":"{}","nodes":"COL_"}})", mode));
        const Guid collider = deriveGuid(kModel, "collision");
        CHECK(cook(source, root.path() / "a").failed == 0);
        CHECK(cook(source, root.path() / "b").failed == 0);
        const auto first = artifact(root.path() / "a", collider, AssetType::Collider);
        CHECK(first == artifact(root.path() / "b", collider, AssetType::Collider));
        const cooker::CookStats again = cook(source, root.path() / "a");
        CHECK(again.hits == 1);
        CHECK(again.misses == 0);
        CHECK(again.written == 0);

        auto library = runtime::SimulationLibrary::open(root.path() / "a");
        REQUIRE(library.has_value());
        const auto loaded = library->collider(collider);
        REQUIRE(loaded.has_value());
        CHECK((*loaded)->isMesh() == (mode == "mesh"));
        // Node transforms are baked, and the render cube is not part of the collider.
        CHECK((*loaded)->boundsMin().x == doctest::Approx(-4.0F).epsilon(1e-3));
        CHECK((*loaded)->boundsMax().x == doctest::Approx(2.0F).epsilon(1e-3));
        // Collision nodes are not rendered.
        CHECK(cookedModel(root.path() / "a", kModel).parts.size() == 1);
    }
}

TEST_CASE("a mesh collider maps glTF materials to physics materials") {
    const ScratchDir root("cook-collision");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    writePhysicsMaterial(source, R"({"friction":0.8,"restitution":0.1,"surface":"wood"})");
    writeModel(source,
               std::format(R"({{"mode":"mesh","materials":{{"wood":"{}"}}}})", toString(kWood)));
    CHECK(cook(source, out).failed == 0);

    const Guid collider = deriveGuid(kModel, "collision");
    const auto file = runtime::readCookedCollider(artifact(out, collider, AssetType::Collider));
    REQUIRE(file.has_value());
    CHECK(file->materials == std::vector<Guid>{kWood, Guid{}}); // "ice" has no entry.
    const runtime::Manifest manifest = readManifestAt(out);
    CHECK(std::ranges::equal(manifest.dependenciesOf(*manifest.find(collider)), std::array{kWood}));
    // Without "nodes" the collider covers the render geometry, which stays rendered.
    CHECK(cookedModel(out, kModel).parts.size() == 3);

    const auto material =
        runtime::readCookedPhysicsMaterial(artifact(out, kWood, AssetType::PhysicsMaterial));
    REQUIRE(material.has_value());
    CHECK(material->friction == 0.8F);
    CHECK(material->restitution == 0.1F);
    CHECK(std::string_view(material->surface.data()) == "wood");
}

TEST_CASE("a procmesh takes a collider, and a scene depends on what its bodies name") {
    const ScratchDir root("cook-collision");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    writePhysicsMaterial(source, "{}");
    writeText(source / "ball.procmesh.json", R"({"shape":"sphere","radius":0.5})");
    const Guid ball = deriveGuid(Guid{}, "ball");
    const Guid collider = deriveGuid(ball, "collision");
    writeText(source / "ball.procmesh.json.meta.json",
              std::format(R"({{"guid":"{}","collision":{{"mode":"hull"}}}})", toString(ball)));
    writeText(source / "room.scene.json",
              std::format(R"({{"schema_version":12,"entities":[{{"id":1,"components":)"
                          R"({{"Transform":{{}},"RigidBody":{{"shape":"Collider",)"
                          R"("collider":"{}","material":"{}"}}}}}}]}})",
                          toString(collider), toString(kWood)));
    const Guid scene = deriveGuid(Guid{}, "room");
    writeText(source / "room.scene.json.meta.json",
              std::format(R"({{"guid":"{}"}})", toString(scene)));
    CHECK(cook(source, out).failed == 0);

    const runtime::Manifest manifest = readManifestAt(out);
    const runtime::cooked::ManifestEntry* entry = manifest.find(scene);
    REQUIRE(entry != nullptr);
    std::array expected{collider, kWood};
    std::ranges::sort(expected);
    CHECK(std::ranges::equal(manifest.dependenciesOf(*entry), expected));
    auto library = runtime::SimulationLibrary::open(out);
    REQUIRE(library.has_value());
    const auto loaded = library->collider(collider);
    REQUIRE(loaded.has_value());
    CHECK((*loaded)->boundsMax().y == doctest::Approx(0.5F).epsilon(0.01));
}

namespace {

/// Whether the source of `meta` under `root` fails to cook with an error that names `source`.
bool failsNaming(const std::filesystem::path& root, std::string_view meta,
                 std::string_view source) {
    if (cook(root / "source", root / "out").failed != 1) {
        return false;
    }
    const cooker::CookOptions options{.sourceRoot = root / "source", .outDir = root / "out"};
    cooker::CookStats stats;
    const auto cooked =
        cooker::loadSource(options, root / "source" / meta).and_then([&](const cooker::Source& s) {
            return cooker::cookSource(options, s, stats);
        });
    INFO((cooked ? std::string("no error") : cooked.error().message));
    CHECK((!cooked && cooked.error().message.contains(source)));
    return true;
}

} // namespace

TEST_CASE("bad collision settings and physics materials fail the cook") {
    const std::string wood = toString(kWood);
    const std::array collisions{
        std::string(R"({})"),
        std::string(R"({"mode":"box"})"),
        std::string(R"({"mode":"mesh","node":"COL_"})"),
        std::string(R"({"mode":"mesh","nodes":"UCX_"})"), // No such node.
        std::string(R"({"mode":"mesh","materials":{"wood":"nope"}})"),
        std::format(R"({{"mode":"mesh","materials":{{"metal":"{}"}}}})", wood),
        // One hull over two physics materials.
        std::format(R"({{"mode":"hull","nodes":"COL_","materials":{{"wood":"{}"}}}})", wood),
    };
    for (const std::string& collision : collisions) {
        CAPTURE(collision);
        const ScratchDir root("cook-collision");
        writeModel(root.path() / "source", collision);
        CHECK(failsNaming(root.path(), "crate.glb.meta.json", "crate"));
    }
    // A flat node has no hull.
    const ScratchDir flat("cook-collision");
    writeModel(flat.path() / "source", R"({"mode":"hull"})",
               R"({"name":"flat","mesh":0,"scale":[1,0.0001,1]})", 1);
    CHECK(failsNaming(flat.path(), "crate.glb.meta.json", "crate"));

    for (const std::string_view material :
         {R"({"friction":-1})", R"({"restitution":1.5})", R"({"bounce":1})", R"({"surface":1})",
          R"({"friction":1e4})",
          R"({"surface":"0123456789012345678901234567890123456789012345678901234567890123"})"}) {
        CAPTURE(material);
        const ScratchDir root("cook-collision");
        writePhysicsMaterial(root.path() / "source", material);
        CHECK(failsNaming(root.path(), "wood.physmat.json.meta.json", "wood"));
    }
    // Neither a physics material nor a texture has a shape.
    const ScratchDir misplaced("cook-collision");
    writeText(misplaced.path() / "source/wood.physmat.json", "{}");
    writeText(misplaced.path() / "source/wood.physmat.json.meta.json",
              std::format(R"({{"guid":"{}","collision":{{"mode":"mesh"}}}})", wood));
    CHECK(failsNaming(misplaced.path(), "wood.physmat.json.meta.json", "wood"));
}

TEST_CASE("collision glTF fails on triangle strips/fans and skips points/lines") {
    const auto makeGlb = [](int mode) {
        BinaryWriter bin;
        for (const float v : {0.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 0.0F, 1.0F, 0.0F}) {
            bin.f32(v);
        }
        const std::string json = std::format(
            R"({{"asset":{{"version":"2.0"}},"scene":0,"scenes":[{{"nodes":[0,1]}}],)"
            R"("nodes":[{{"name":"render","mesh":0}},{{"name":"COL_box","mesh":1}}],)"
            R"("meshes":[{{"primitives":[{{"attributes":{{"POSITION":0}},"mode":4}}]}},)"
            R"({{"primitives":[{{"attributes":{{"POSITION":0}},"mode":{}}},)"
            R"({{"attributes":{{"POSITION":0}},"mode":4}}]}}],)"
            R"("buffers":[{{"byteLength":{}}}],)"
            R"("bufferViews":[{{"buffer":0,"byteOffset":0,"byteLength":36}}],)"
            R"("accessors":[{{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"}}]}})",
            mode, bin.size());
        return glbOf(json, bin.take());
    };
    const auto cookMode = [&](int mode, std::string_view expectedError) {
        const ScratchDir root("cook-collision-mode");
        const std::filesystem::path source = root.path() / "source";
        std::filesystem::create_directories(source);
        REQUIRE(platform::writeFileAtomic(source / "shape.glb", makeGlb(mode)).has_value());
        writeText(source / "shape.glb.meta.json",
                  std::format(R"({{"guid":"{}","collision":{{"mode":"mesh","nodes":"COL_"}}}})",
                              toString(kModel)));
        if (expectedError.empty()) {
            CHECK(cook(source, root.path() / "out").failed == 0);
            return;
        }
        CHECK(failsNaming(root.path(), "shape.glb.meta.json", expectedError));
    };
    cookMode(5, "strip"); // triangle strip
    cookMode(6, "fan");   // triangle fan
    cookMode(1, {});      // lines skipped with warning
}

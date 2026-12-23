// SPDX-License-Identifier: Apache-2.0
// Cooked asset formats (docs/data_model.md §4): KTX2, .kmesh and manifest round trips, and
// rejection of truncated or inconsistent files.

#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/ktx2.hpp>
#include <kagami/runtime/manifest.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace runtime = kagami::runtime;
namespace cooked = kagami::runtime::cooked;

namespace {

std::vector<std::byte> pattern(std::size_t size, std::uint8_t seed) {
    std::vector<std::byte> bytes(size);
    for (std::size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<std::byte>((i * 31U) + seed);
    }
    return bytes;
}

cooked::ManifestEntry entry(kagami::Guid guid, cooked::AssetType type, const char* path) {
    cooked::ManifestEntry e{.guid = guid, .type = type, .size = 64};
    std::memcpy(e.path.data(), path, std::strlen(path));
    return e;
}

} // namespace

TEST_CASE("KTX2 round-trips a BC7 mip chain and rejects malformed files") {
    runtime::Ktx2Image image{.format = runtime::TextureFormat::Bc7Srgb, .width = 13, .height = 6};
    for (std::uint32_t level = 0; level < 4; ++level) {
        image.levels.push_back(
            pattern(runtime::ktx2LevelBytes(13, 6, level), static_cast<std::uint8_t>(level)));
    }
    CHECK(image.levels[0].size() == 4 * 2 * 16);
    CHECK(image.levels[3].size() == 16);
    const std::vector<std::byte> bytes = runtime::writeKtx2(image);
    const auto read = runtime::readKtx2(bytes);
    REQUIRE(read.has_value());
    CHECK(read->format == runtime::TextureFormat::Bc7Srgb);
    CHECK(read->width == 13);
    CHECK(read->height == 6);
    CHECK(read->levels == image.levels);

    std::vector<std::byte> truncated(bytes.begin(), bytes.end() - 1);
    CHECK_FALSE(runtime::readKtx2(truncated).has_value());
    std::vector<std::byte> badMagic = bytes;
    badMagic[1] = std::byte{0};
    CHECK_FALSE(runtime::readKtx2(badMagic).has_value());
    std::vector<std::byte> tooManyLevels = bytes;
    tooManyLevels[40] = std::byte{9}; // levelCount (header offset 40) beyond log2(13) + 1
    CHECK_FALSE(runtime::readKtx2(tooManyLevels).has_value());
}

TEST_CASE(".kmesh round-trips and validates its index and page ranges") {
    const runtime::MeshBuffers sphere = runtime::makeSphere(1.0F, 12, 24);
    runtime::CookedMesh mesh{.boundsMin = {-1.0F, -1.0F, -1.0F}, .boundsMax = {1.0F, 1.0F, 1.0F}};
    mesh.vertices = sphere.vertices;
    mesh.indices = sphere.indices;
    // Every meshlet is a terminal level-0 cluster in the fine page; the first triangle's
    // vertices and one BLAS LOD are coarse.
    mesh.meshlets = runtime::buildMeshlets(mesh.vertices, mesh.indices);
    REQUIRE(mesh.meshlets.meshlets.size() > 1);
    const auto clusterCount = static_cast<std::uint32_t>(mesh.meshlets.meshlets.size());
    mesh.clusters.assign(clusterCount,
                         cooked::Cluster{.radius = 1.0F,
                                         .parentRadius = 1.0F,
                                         .parentError = std::numeric_limits<float>::max()});
    mesh.levelBegin.fill(clusterCount);
    mesh.levelBegin[0] = 0;
    mesh.coarseVertexCount = 1 + std::max({mesh.indices[0], mesh.indices[1], mesh.indices[2]});
    mesh.blasLods.push_back(cooked::BlasLod{.indexOffset = 0, .indexCount = 3, .error = 0.1F});
    mesh.blasLodIndices.assign(mesh.indices.begin(), mesh.indices.begin() + 3);
    mesh.coarseBlasLodIndexCount = 3;

    const std::vector<std::byte> bytes = runtime::writeCookedMesh(mesh);
    const auto read = runtime::readCookedMesh(bytes);
    REQUIRE(read.has_value());
    CHECK(runtime::writeCookedMesh(*read) == bytes);
    CHECK(read->meshlets.triangles == mesh.meshlets.triangles);
    CHECK(runtime::lod0Meshlets(*read).triangles == mesh.meshlets.triangles);

    runtime::CookedMesh broken = mesh;
    broken.blasLods[0].indexCount = 6; // past the BLAS LOD index list
    CHECK_FALSE(runtime::readCookedMesh(runtime::writeCookedMesh(broken)).has_value());
    broken = mesh;
    broken.indices[0] = static_cast<std::uint32_t>(mesh.vertices.size());
    CHECK_FALSE(runtime::readCookedMesh(runtime::writeCookedMesh(broken)).has_value());
    broken = mesh;
    broken.coarseVertexCount = 1; // the coarse BLAS LOD references a fine vertex
    CHECK_FALSE(runtime::readCookedMesh(runtime::writeCookedMesh(broken)).has_value());
    broken = mesh;
    broken.clusters.back().level = 1; // outside its levelBegin range
    CHECK_FALSE(runtime::readCookedMesh(runtime::writeCookedMesh(broken)).has_value());
    broken = mesh;
    broken.influences.assign(mesh.vertices.size(), {.joints = {0, 0}, .weights = {65535, 0}});
    CHECK(runtime::readCookedMesh(runtime::writeCookedMesh(broken)).has_value());
    broken.influences.back().weights = {65535, 1}; // more than 1 in total
    CHECK_FALSE(runtime::readCookedMesh(runtime::writeCookedMesh(broken)).has_value());
    broken.influences.pop_back(); // fewer than vertices
    CHECK_FALSE(runtime::readCookedMesh(runtime::writeCookedMesh(broken)).has_value());
    CHECK_FALSE(runtime::readCookedMesh(std::span(bytes).first(bytes.size() / 2)).has_value());
}

TEST_CASE("manifest lookups go through sorted GUIDs; unsafe paths are rejected") {
    const kagami::Guid model{.high = 1, .low = 2};
    const kagami::Guid mesh{.high = 3, .low = 4};
    runtime::Manifest manifest;
    manifest.entries.push_back(entry(model, cooked::AssetType::Model, "data/a.kmodel"));
    manifest.entries.push_back(entry(mesh, cooked::AssetType::Mesh, "data/b.kmesh"));
    manifest.entries[0].dependencyCount = 1;
    manifest.dependencies.push_back(mesh);

    const auto read = runtime::readManifest(runtime::writeManifest(manifest));
    REQUIRE(read.has_value());
    const cooked::ManifestEntry* found = read->find(model);
    REQUIRE(found != nullptr);
    CHECK(runtime::Manifest::pathOf(*found) == "data/a.kmodel");
    CHECK(read->dependenciesOf(*found).front() == mesh);
    CHECK(read->find(kagami::Guid{.high = 9}) == nullptr);

    runtime::Manifest unsorted = manifest;
    std::swap(unsorted.entries[0], unsorted.entries[1]);
    CHECK_FALSE(runtime::readManifest(runtime::writeManifest(unsorted)).has_value());
    runtime::Manifest escaping = manifest;
    escaping.entries[1] = entry(mesh, cooked::AssetType::Mesh, "../secret");
    CHECK_FALSE(runtime::readManifest(runtime::writeManifest(escaping)).has_value());
    runtime::Manifest dangling = manifest;
    dangling.entries[0].dependencyCount = 2;
    CHECK_FALSE(runtime::readManifest(runtime::writeManifest(dangling)).has_value());
}

TEST_CASE("serializedSize matches what the generated serializers write") {
    const auto written = [](const auto& value) {
        kagami::BinaryWriter out;
        cooked::write(out, value);
        return out.size();
    };
    namespace r = cooked::reflection;
    using kagami::reflect::serializedSize;
    CHECK(written(cooked::FileHeader{}) == serializedSize(r::kFileHeaderInfo));
    CHECK(written(cooked::ManifestEntry{}) == serializedSize(r::kManifestEntryInfo));
    CHECK(written(cooked::MeshHeader{}) == serializedSize(r::kMeshHeaderInfo));
    CHECK(written(cooked::Cluster{}) == serializedSize(r::kClusterInfo));
    CHECK(written(cooked::BlasLod{}) == serializedSize(r::kBlasLodInfo));
    CHECK(written(cooked::Material{}) == serializedSize(r::kMaterialInfo));
    CHECK(written(cooked::Part{}) == serializedSize(r::kPartInfo));
    CHECK(written(cooked::ModelHeader{}) == serializedSize(r::kModelHeaderInfo));
}

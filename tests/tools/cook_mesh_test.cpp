// SPDX-License-Identifier: Apache-2.0
// Mesh cooking: the cluster LOD DAG, BLAS LODs and the coarse/fine pages (docs/geometry.md §3).

#include "cook_mesh.hpp"

#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstdint>
#include <vector>

namespace {

using namespace kagami;

/// Each triangle as its vertex triple rotated to start at the smallest index (winding kept).
std::vector<std::array<std::uint32_t, 3>> triangleSet(std::vector<std::uint32_t> indices) {
    std::vector<std::array<std::uint32_t, 3>> out;
    for (std::size_t i = 0; i < indices.size(); i += 3) {
        std::array t{indices[i], indices[i + 1], indices[i + 2]};
        std::ranges::rotate(t, std::ranges::min_element(t));
        out.push_back(t);
    }
    std::ranges::sort(out);
    return out;
}

std::vector<std::uint32_t> meshletIndices(const runtime::MeshletSet& set) {
    std::vector<std::uint32_t> out;
    for (const gpu::Meshlet& m : set.meshlets) {
        for (std::uint32_t t = 0; t < m.triangleCount; ++t) {
            const std::uint32_t packed = set.triangles[m.triangleOffset + t];
            for (const std::uint32_t shift : {0U, 8U, 16U}) {
                out.push_back(set.vertices[m.vertexOffset + ((packed >> shift) & 0xffU)]);
            }
        }
    }
    return out;
}

runtime::CookedMesh cookSphere(cooker::MeshPages pages) {
    const runtime::MeshBuffers sphere = runtime::makeSphere(1.0F, 64, 128);
    auto mesh = cooker::cookMesh(sphere.vertices, sphere.indices, pages);
    REQUIRE(mesh.has_value());
    const auto read = runtime::readCookedMesh(runtime::writeCookedMesh(*mesh));
    REQUIRE(read.has_value()); // also runs the reader's page and range checks
    return *mesh;
}

} // namespace

TEST_CASE("cooked meshes draw their LOD0 triangles as level-0 clusters") {
    const runtime::CookedMesh mesh = cookSphere(cooker::MeshPages::Split);
    CHECK(triangleSet(meshletIndices(runtime::lod0Meshlets(mesh))) == triangleSet(mesh.indices));
}

TEST_CASE("the cluster DAG is monotonic and coarser levels hold fewer triangles") {
    const runtime::CookedMesh mesh = cookSphere(cooker::MeshPages::Split);
    REQUIRE(mesh.levelBegin[2] > mesh.levelBegin[1]); // at least two levels
    for (const runtime::cooked::Cluster& c : mesh.clusters) {
        CHECK(c.parentError >= c.error);
        CHECK((c.level == 0) == (c.error == 0.0F));
    }
    const auto levelTriangles = [&](std::uint32_t level) {
        std::uint32_t total = 0;
        for (std::uint32_t i = mesh.levelBegin[level]; i < mesh.levelBegin[level + 1]; ++i) {
            total += mesh.meshlets.meshlets[i].triangleCount;
        }
        return total;
    };
    CHECK(levelTriangles(1) < levelTriangles(0));
}

TEST_CASE("the coarse page holds the coarse levels, terminal clusters and BLAS LOD2-LOD3") {
    const runtime::CookedMesh mesh = cookSphere(cooker::MeshPages::Split);
    const std::size_t lod0Triangles = mesh.indices.size() / 3;
    CHECK(mesh.coarseMeshletTriangleCount > 0);
    CHECK(mesh.coarseMeshletTriangleCount * 4 < mesh.meshlets.triangles.size());
    CHECK(mesh.coarseVertexCount < mesh.vertices.size());
    CHECK(mesh.streamable());
    for (std::size_t i = 0; i < mesh.clusters.size(); ++i) {
        const bool coarse =
            mesh.meshlets.meshlets[i].triangleOffset < mesh.coarseMeshletTriangleCount;
        if (mesh.clusters[i].parentError == FLT_MAX) {
            CHECK(coarse);
        }
        if (mesh.clusters[i].level == 0 && coarse) {
            CHECK(mesh.clusters[i].parentError == FLT_MAX);
        }
    }
    REQUIRE(mesh.blasLods.size() == 3);
    float error = 0.0F;
    for (std::size_t i = 0; i < 3; ++i) {
        const runtime::cooked::BlasLod& lod = mesh.blasLods[i];
        CHECK(lod.indexCount / 3 < lod0Triangles >> i);
        CHECK(lod.error >= error);
        error = lod.error;
        CHECK((lod.indexOffset < mesh.coarseBlasLodIndexCount) == (i >= 1));
    }
}

TEST_CASE("single-page meshes keep every stream in the coarse page") {
    const runtime::CookedMesh mesh = cookSphere(cooker::MeshPages::Single);
    CHECK_FALSE(mesh.streamable());
    CHECK(mesh.coarseVertexCount == mesh.vertices.size());
    CHECK(mesh.coarseMeshletVertexCount == mesh.meshlets.vertices.size());
    CHECK(mesh.coarseMeshletTriangleCount == mesh.meshlets.triangles.size());
    CHECK(mesh.coarseBlasLodIndexCount == mesh.blasLodIndices.size());
}

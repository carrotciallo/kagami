// SPDX-License-Identifier: Apache-2.0
// Mesh cooking: the cluster LOD DAG, BLAS LODs and the coarse/fine pages (docs/geometry.md §3).

#include "cook_mesh.hpp"
#include "mesh_tangents.hpp"

#include <kagami/core/math.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstddef>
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

TEST_CASE("a part thinner than the BLAS LOD error bound keeps a finer list instead of none") {
    // A closed 1 m x 5 mm x 5 mm rod: simplification may collapse its whole cross-section.
    std::vector<gpu::MeshVertex> vertices;
    for (const std::uint32_t i : {0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U}) {
        vertices.push_back({.position = {(i & 1U) != 0 ? 1.0F : 0.0F, (i & 2U) != 0 ? 0.005F : 0.0F,
                                         (i & 4U) != 0 ? 0.005F : 0.0F},
                            .normal = {0, 1, 0},
                            .tangent = {1, 0, 0, 1},
                            .uv = {0, 0}});
    }
    const std::vector<std::uint32_t> indices{0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4,
                                             2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
    for (const auto pages : {cooker::MeshPages::Split, cooker::MeshPages::Single}) {
        const auto mesh = cooker::cookMesh(vertices, indices, pages);
        REQUIRE(mesh.has_value());
        CHECK(runtime::readCookedMesh(runtime::writeCookedMesh(*mesh)).has_value());
        REQUIRE(mesh->blasLods.size() == 3);
        float error = 0.0F;
        for (const runtime::cooked::BlasLod& lod : mesh->blasLods) {
            CHECK(lod.indexCount >= 3);
            CHECK(lod.error >= error);
            error = lod.error;
        }
    }
}

TEST_CASE("long edges are split alike on both sides of a seam") {
    // Two 40 m x 1 m strips that share an edge but not its vertices, as at a seam.
    std::vector<gpu::MeshVertex> vertices;
    for (const float z : {0.0F, 1.0F, 1.0F, 2.0F}) {
        for (const float x : {0.0F, 40.0F}) {
            vertices.push_back({.position = {x, 0, z},
                                .normal = {0, 1, 0},
                                .tangent = {1, 0, 0, 1},
                                .uv = {x / 40.0F, z / 2.0F}});
        }
    }
    std::vector<std::uint32_t> indices{0, 2, 1, 1, 2, 3, 4, 6, 5, 5, 6, 7};
    cooker::splitLongEdges(vertices, indices);
    float longest = 0.0F;
    double area = 0.0;
    std::vector<float> seam; // The x of every vertex between the strips.
    for (std::size_t i = 0; i < indices.size(); i += 3) {
        const std::array t{indices[i], indices[i + 1], indices[i + 2]};
        std::array<Vec3, 3> p{};
        std::ranges::transform(t, p.begin(), [&](std::uint32_t v) {
            const gpu::Float3& at = vertices[v].position;
            return Vec3{at.x, at.y, at.z};
        });
        for (std::size_t e = 0; e < 3; ++e) {
            const Vec3 d = p.at((e + 1) % 3) - p.at(e);
            longest = std::max(longest, std::sqrt(dot(d, d)));
        }
        const Vec3 n = cross(p[1] - p[0], p[2] - p[0]);
        CHECK(n.y > 0.0F); // The winding is kept.
        area += 0.5 * n.y;
    }
    for (const gpu::MeshVertex& v : vertices) {
        CHECK(v.uv.x == doctest::Approx(v.position.x / 40.0F));
        if (v.position.z == 1.0F) {
            seam.push_back(v.position.x);
        }
    }
    CHECK(longest <= 2.0F);
    CHECK(area == doctest::Approx(80.0));
    // Both strips have the same vertices along the seam.
    std::ranges::sort(seam);
    REQUIRE(seam.size() % 2 == 0);
    for (std::size_t i = 0; i < seam.size(); i += 2) {
        CHECK(seam[i] == seam[i + 1]);
    }
}

TEST_CASE("tangents follow u and bitangents point to smaller v, as in glTF") {
    const runtime::MeshBuffers sphere = runtime::makeSphere(1.0F, 64, 128);
    std::vector<gpu::MeshVertex> vertices = sphere.vertices;
    std::vector<std::uint32_t> indices = sphere.indices;
    for (gpu::MeshVertex& v : vertices) {
        v.tangent = {v.normal.y, v.normal.z, v.normal.x, -1.0F};
    }
    cooker::generateTangents(vertices, indices);
    CHECK(indices == sphere.indices); // No mirrored texture coordinates: nothing is split.
    REQUIRE(vertices.size() == sphere.vertices.size());
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const gpu::Float4& t = vertices[i].tangent;
        const gpu::Float4& expected = sphere.vertices[i].tangent;
        if (std::abs(vertices[i].normal.y) < 0.99F) { // The coordinates degenerate at the poles.
            CHECK((t.x * expected.x) + (t.y * expected.y) + (t.z * expected.z) > 0.999F);
            CHECK(t.w == expected.w);
        }
    }
}

TEST_CASE("mirrored texture coordinates split the vertices between their halves") {
    // Two quads in the XY plane that share the edge x = 0, with u = |x| and v = 1 - y.
    std::vector<gpu::MeshVertex> vertices;
    for (const float x : {-1.0F, 0.0F, 1.0F}) {
        for (const float y : {0.0F, 1.0F}) {
            vertices.push_back({.position = {x, y, 0.0F},
                                .normal = {0.0F, 0.0F, 1.0F},
                                .tangent = {0.0F, 1.0F, 0.0F, 1.0F},
                                .uv = {std::abs(x), 1.0F - y}});
        }
    }
    std::vector<std::uint32_t> indices{0, 2, 3, 0, 3, 1, 2, 4, 5, 2, 5, 3};
    cooker::generateTangents(vertices, indices);
    REQUIRE(vertices.size() == 8);
    for (std::size_t i = 0; i < indices.size(); ++i) {
        const gpu::MeshVertex& v = vertices[indices[i]];
        const float side = i < 6 ? -1.0F : 1.0F; // Along +-X, where u grows.
        CHECK(v.tangent.x == doctest::Approx(side));
        // cross(+Z, +-X) * w = +Y on both halves.
        CHECK(v.tangent.w == side);
    }
}

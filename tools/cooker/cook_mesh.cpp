// SPDX-License-Identifier: Apache-2.0
#include "cook_mesh.hpp"

#include <clusterlod.h>
#include <meshoptimizer.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <limits>
#include <span>

namespace kagami::cooker {
namespace {

using runtime::CookedMesh;

constexpr std::size_t kStride = sizeof(gpu::MeshVertex);
/// BLAS LOD targets as fractions of the LOD0 triangle count.
constexpr std::array<float, 2> kBlasLodRatios{0.5F, 0.25F};
/// Relative error bound of a BLAS LOD (fraction of the mesh extent).
constexpr float kBlasLodMaxError = 0.02F;

[[nodiscard]] const float* positions(const std::vector<gpu::MeshVertex>& vertices) {
    return &vertices[0].position.x;
}

void appendBlasLods(CookedMesh& mesh) {
    std::vector<std::uint32_t> lod(mesh.indices.size());
    for (const float ratio : kBlasLodRatios) {
        const auto target =
            static_cast<std::size_t>(static_cast<float>(mesh.indices.size()) * ratio) / 3 * 3;
        float error = 0.0F;
        const std::size_t count =
            meshopt_simplify(lod.data(), mesh.indices.data(), mesh.indices.size(),
                             positions(mesh.vertices), mesh.vertices.size(), kStride,
                             std::max<std::size_t>(target, 3), kBlasLodMaxError, 0, &error);
        mesh.blasLods.push_back(runtime::cooked::BlasLod{
            .indexOffset = static_cast<std::uint32_t>(mesh.blasLodIndices.size()),
            .indexCount = static_cast<std::uint32_t>(count),
            .error = error});
        mesh.blasLodIndices.insert(mesh.blasLodIndices.end(), lod.begin(),
                                   lod.begin() + static_cast<std::ptrdiff_t>(count));
    }
}

/// clodBuild output: groups arrive in order; each cluster records the group it refines.
struct ClusterSink {
    CookedMesh* mesh;
    std::vector<clodBounds> groups;

    int operator()(const clodGroup& group, const clodCluster* clusters, std::size_t count) {
        for (const clodCluster& cluster : std::span(clusters, count)) {
            // Own error: the group this cluster was simplified from (exact geometry has none).
            const clodBounds own =
                cluster.refined < 0
                    ? clodBounds{.center = {cluster.bounds.center[0], cluster.bounds.center[1],
                                            cluster.bounds.center[2]},
                                 .radius = cluster.bounds.radius,
                                 .error = 0.0F}
                    : groups[static_cast<std::size_t>(cluster.refined)];
            mesh->clusters.push_back(runtime::cooked::Cluster{
                .center = {own.center[0], own.center[1], own.center[2]},
                .radius = own.radius,
                .error = own.error,
                .parentCenter = {group.simplified.center[0], group.simplified.center[1],
                                 group.simplified.center[2]},
                .parentRadius = group.simplified.radius,
                .parentError = group.simplified.error,
                .level = static_cast<std::uint32_t>(group.depth),
                .indexOffset = static_cast<std::uint32_t>(mesh->clusterIndices.size()),
                .indexCount = static_cast<std::uint32_t>(cluster.index_count),
            });
            const std::span<const unsigned int> indices(cluster.indices, cluster.index_count);
            mesh->clusterIndices.insert(mesh->clusterIndices.end(), indices.begin(), indices.end());
        }
        groups.push_back(group.simplified);
        return static_cast<int>(groups.size() - 1);
    }
};

void appendClusterLod(CookedMesh& mesh) {
    const clodConfig config = clodDefaultConfig(gpu::kMeshletMaxTriangles);
    const clodMesh source{.indices = mesh.indices.data(),
                          .index_count = mesh.indices.size(),
                          .vertex_count = mesh.vertices.size(),
                          .vertex_positions = positions(mesh.vertices),
                          .vertex_positions_stride = kStride,
                          .vertex_attributes = nullptr,
                          .vertex_attributes_stride = 0,
                          .vertex_lock = nullptr,
                          .attribute_weights = nullptr,
                          .attribute_count = 0,
                          .attribute_protect_mask = 0};
    ClusterSink sink{.mesh = &mesh, .groups = {}};
    clodBuild(config, source,
              [&sink](clodGroup group, const clodCluster* clusters, std::size_t count) {
                  return sink(group, clusters, count);
              });
}

} // namespace

CookedMesh cookMesh(std::vector<gpu::MeshVertex> vertices, std::vector<std::uint32_t> indices) {
    // Vertex cache order, then fetch order (remaps vertices in place).
    meshopt_optimizeVertexCache(indices.data(), indices.data(), indices.size(), vertices.size());
    const std::size_t unique = meshopt_optimizeVertexFetch(
        vertices.data(), indices.data(), indices.size(), vertices.data(), vertices.size(), kStride);
    vertices.resize(unique);

    constexpr float kInf = std::numeric_limits<float>::infinity();
    CookedMesh mesh{.boundsMin = {kInf, kInf, kInf}, .boundsMax = {-kInf, -kInf, -kInf}};
    for (const gpu::MeshVertex& v : vertices) {
        mesh.boundsMin =
            Vec3{std::min(mesh.boundsMin.x, v.position.x), std::min(mesh.boundsMin.y, v.position.y),
                 std::min(mesh.boundsMin.z, v.position.z)};
        mesh.boundsMax =
            Vec3{std::max(mesh.boundsMax.x, v.position.x), std::max(mesh.boundsMax.y, v.position.y),
                 std::max(mesh.boundsMax.z, v.position.z)};
    }
    mesh.vertices = std::move(vertices);
    mesh.indices = std::move(indices);
    mesh.meshlets = runtime::buildMeshlets(mesh.vertices, mesh.indices);
    appendClusterLod(mesh);
    appendBlasLods(mesh);
    return mesh;
}

} // namespace kagami::cooker

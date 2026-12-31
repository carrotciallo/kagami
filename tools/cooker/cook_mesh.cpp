// SPDX-License-Identifier: Apache-2.0
#include "cook_mesh.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/math.hpp>

#include <clusterlod.h>
#include <meshoptimizer.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <format>
#include <limits>
#include <span>
#include <unordered_map>

namespace kagami::cooker {
namespace {

using runtime::CookedMesh;
using runtime::cooked::Cluster;

constexpr std::size_t kStride = sizeof(gpu::MeshVertex);
/// BLAS LOD1-LOD3 targets as fractions of the LOD0 triangle count (docs/geometry.md §3.2).
constexpr std::array<float, 3> kBlasLodRatios{0.5F, 0.25F, 0.125F};
/// BLAS LODs from this index on go to the coarse page.
constexpr std::size_t kCoarseBlasLod = 1;
/// Relative error bound of a BLAS LOD (fraction of the mesh extent).
constexpr float kBlasLodMaxError = 0.02F;
/// Edges longer than this many meters, or than this share of a larger mesh, are split.
constexpr float kLongEdge = 2.0F;
constexpr float kLongEdgeShare = 1.0F / 64.0F;
/// Relative tolerance of the DAG bounds checks (rounding in the merged spheres).
constexpr float kBoundsEpsilon = 1e-5F;
constexpr std::uint32_t kUnmapped = std::numeric_limits<std::uint32_t>::max();

[[nodiscard]] const float* positions(const std::vector<gpu::MeshVertex>& vertices) {
    return &vertices[0].position.x;
}

[[nodiscard]] gpu::MeshVertex middle(const gpu::MeshVertex& a, const gpu::MeshVertex& b) {
    const auto half = [](float x, float y) { return 0.5F * (x + y); };
    const auto unit = [&](float ax, float ay, float az, float bx, float by, float bz) {
        const Vec3 v{half(ax, bx), half(ay, by), half(az, bz)};
        const float length = std::sqrt(dot(v, v));
        return length > 0.0F ? v * (1.0F / length) : Vec3{ax, ay, az};
    };
    const Vec3 n = unit(a.normal.x, a.normal.y, a.normal.z, b.normal.x, b.normal.y, b.normal.z);
    const Vec3 t =
        unit(a.tangent.x, a.tangent.y, a.tangent.z, b.tangent.x, b.tangent.y, b.tangent.z);
    return {.position = {half(a.position.x, b.position.x), half(a.position.y, b.position.y),
                         half(a.position.z, b.position.z)},
            .normal = {n.x, n.y, n.z},
            .tangent = {t.x, t.y, t.z, a.tangent.w},
            .uv = {half(a.uv.x, b.uv.x), half(a.uv.y, b.uv.y)}};
}

/// One clodBuild cluster before page assignment; `indices` index the mesh vertices.
struct RawCluster {
    Cluster lod;
    std::vector<std::uint32_t> indices;
};

/// clodBuild output: groups arrive in order; each cluster records the group it refines.
struct ClusterSink {
    std::vector<RawCluster>* out;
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
            const std::span<const unsigned int> indices(cluster.indices, cluster.index_count);
            out->push_back(RawCluster{
                .lod =
                    Cluster{.center = {own.center[0], own.center[1], own.center[2]},
                            .radius = own.radius,
                            .error = own.error,
                            .parentCenter = {group.simplified.center[0], group.simplified.center[1],
                                             group.simplified.center[2]},
                            .parentRadius = group.simplified.radius,
                            .parentError = group.simplified.error,
                            .level = static_cast<std::uint32_t>(group.depth)},
                .indices = {indices.begin(), indices.end()}});
        }
        groups.push_back(group.simplified);
        return static_cast<int>(groups.size() - 1);
    }
};

/// MeshVertex from its normal on, as the attributes of the cluster simplifier.
constexpr std::size_t kUvAttribute =
    (offsetof(gpu::MeshVertex, uv) - offsetof(gpu::MeshVertex, normal)) / sizeof(float);
constexpr std::size_t kAttributes = kUvAttribute + 2;
/// What a normal that is off by one counts, in extents of the group of clusters that is simplified:
/// with the edges of such a group two pixels long, half a radian is the error of half a pixel that
/// LOD selection allows.
constexpr float kNormalWeight = 0.02F;
/// Edges across such a group.
constexpr float kGroupEdges = 32.0F;

/// A UV counts as the distance on the surface that it is off by. Without it whatever is flat went
/// at no error, and took the carving and the seams of its textures along.
[[nodiscard]] std::array<float, kAttributes>
attributeWeights(const std::vector<gpu::MeshVertex>& vertices,
                 const std::vector<std::uint32_t>& indices) {
    double area = 0.0;
    double uvArea = 0.0;
    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
        const gpu::MeshVertex& a = vertices[indices[i]];
        const gpu::MeshVertex& b = vertices[indices[i + 1]];
        const gpu::MeshVertex& c = vertices[indices[i + 2]];
        const Vec3 ab{b.position.x - a.position.x, b.position.y - a.position.y,
                      b.position.z - a.position.z};
        const Vec3 ac{c.position.x - a.position.x, c.position.y - a.position.y,
                      c.position.z - a.position.z};
        const Vec3 n = cross(ab, ac);
        area += 0.5 * std::sqrt(dot(n, n));
        uvArea += 0.5 * std::abs(((b.uv.x - a.uv.x) * (c.uv.y - a.uv.y)) -
                                 ((b.uv.y - a.uv.y) * (c.uv.x - a.uv.x)));
    }
    std::array<float, kAttributes> weights{kNormalWeight, kNormalWeight, kNormalWeight};
    const double edge = std::sqrt(6.0 * area / static_cast<double>(indices.size()));
    const double extent = std::min<double>(
        meshopt_simplifyScale(positions(vertices), vertices.size(), kStride), kGroupEdges * edge);
    if (uvArea > 0.0 && extent > 0.0) {
        const auto weight = static_cast<float>(std::sqrt(area / uvArea) / extent);
        weights[kUvAttribute] = weight;
        weights[kUvAttribute + 1] = weight;
    }
    return weights;
}

[[nodiscard]] std::vector<RawCluster> buildClusters(const std::vector<gpu::MeshVertex>& vertices,
                                                    const std::vector<std::uint32_t>& indices) {
    clodConfig config = clodDefaultConfig(gpu::kMeshletMaxTriangles);
    config.max_vertices = gpu::kMeshletMaxVertices;
    // Level 1 rotates triangles for compressibility. The VisBuffer resolve interpolates in the
    // stored vertex order, so keep the source order: LOD0 then shades exactly as before B1.
    config.optimize_clusters_level = 0;
    // The error of a flat relief or picture is all in its attributes.
    config.simplify_error_clamped = false;
    config.simplify_error_factor_sloppy = 4.0F; // Knows of no attributes.
    const std::array<float, kAttributes> weights = attributeWeights(vertices, indices);
    const clodMesh source{.indices = indices.data(),
                          .index_count = indices.size(),
                          .vertex_count = vertices.size(),
                          .vertex_positions = positions(vertices),
                          .vertex_positions_stride = kStride,
                          .vertex_attributes = &vertices[0].normal.x,
                          .vertex_attributes_stride = kStride,
                          .vertex_lock = nullptr,
                          .attribute_weights = weights.data(),
                          .attribute_count = weights.size(),
                          // Seams of the UVs stay, which the simplifier else welds.
                          .attribute_protect_mask = 3U << kUvAttribute};
    std::vector<RawCluster> clusters;
    ClusterSink sink{.out = &clusters, .groups = {}};
    clodBuild(config, source,
              [&sink](clodGroup group, const clodCluster* emitted, std::size_t count) {
                  return sink(group, emitted, count);
              });
    std::ranges::stable_sort(clusters, {}, [](const RawCluster& c) { return c.lod.level; });
    return clusters;
}

/// The DAG properties cluster LOD selection relies on (docs/geometry.md §3.1).
[[nodiscard]] Result<void> checkDag(std::span<const RawCluster> clusters) {
    if (const std::uint32_t depth = clusters.back().lod.level + 1;
        depth > runtime::cooked::kMaxClusterLevels) {
        std::size_t triangles = 0;
        for (const RawCluster& c : clusters) {
            triangles += c.lod.level == 0 ? c.indices.size() / 3 : 0;
        }
        return makeError(ErrorCode::Unsupported,
                         std::format("cluster LOD hierarchy of {} triangles has {} levels; at "
                                     "most {} are supported",
                                     triangles, depth, runtime::cooked::kMaxClusterLevels));
    }
    for (const RawCluster& raw : clusters) {
        const Cluster& c = raw.lod;
        const float dx = c.parentCenter.x - c.center.x;
        const float dy = c.parentCenter.y - c.center.y;
        const float dz = c.parentCenter.z - c.center.z;
        const float scale = c.parentRadius + std::abs(c.parentCenter.x) +
                            std::abs(c.parentCenter.y) + std::abs(c.parentCenter.z);
        const float reach = std::sqrt((dx * dx) + (dy * dy) + (dz * dz)) + c.radius;
        if (!(c.parentError >= c.error) || reach > c.parentRadius + (kBoundsEpsilon * scale)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("cluster LOD DAG not monotonic at level {}: error {} -> "
                                         "{}, sphere reach {} > parent radius {}",
                                         c.level, c.error, c.parentError, reach, c.parentRadius));
        }
    }
    return {};
}

/// The lowest level whose clusters hold at most 1/8 of the LOD0 triangles (`Lc`), or one past
/// the deepest level when none does.
[[nodiscard]] std::uint32_t coarseLevel(std::span<const RawCluster> clusters,
                                        std::size_t lod0Indices) {
    std::array<std::size_t, runtime::cooked::kMaxClusterLevels> levelIndices{};
    for (const RawCluster& c : clusters) {
        levelIndices[c.lod.level] += c.indices.size();
    }
    for (std::uint32_t level = 0; level < levelIndices.size(); ++level) {
        if (levelIndices[level] > 0 && levelIndices[level] * 8 <= lod0Indices) {
            return level;
        }
    }
    return runtime::cooked::kMaxClusterLevels;
}

/// Coarse-page clusters (docs/geometry.md §3.3): levels from `lc` on, and terminal clusters.
[[nodiscard]] bool isCoarse(const RawCluster& c, std::uint32_t lc) {
    return c.lod.level >= lc || c.lod.parentError == FLT_MAX;
}

/// Index lists of BLAS LOD1-LOD3 with their absolute errors.
using BlasLods = std::array<std::pair<std::vector<std::uint32_t>, float>, kBlasLodRatios.size()>;

[[nodiscard]] BlasLods simplifyBlasLods(const std::vector<gpu::MeshVertex>& vertices,
                                        const std::vector<std::uint32_t>& indices) {
    const float scale = meshopt_simplifyScale(positions(vertices), vertices.size(), kStride);
    BlasLods lods;
    for (std::size_t i = 0; i < kBlasLodRatios.size(); ++i) {
        std::vector<std::uint32_t> lod(indices.size());
        const auto target =
            static_cast<std::size_t>(static_cast<float>(indices.size()) * kBlasLodRatios[i]) / 3 *
            3;
        float error = 0.0F;
        lod.resize(meshopt_simplify(lod.data(), indices.data(), indices.size(), positions(vertices),
                                    vertices.size(), kStride, std::max<std::size_t>(target, 3),
                                    kBlasLodMaxError, 0, &error));
        // A part thinner than the error bound collapses to nothing: keep the next finer list, so
        // that the mesh stays in the TLAS at every LOD.
        if (lod.empty()) {
            lods[i] = i == 0 ? BlasLods::value_type{indices, 0.0F} : lods[i - 1];
            continue;
        }
        lods[i] = {std::move(lod), error * scale};
    }
    return lods;
}

/// Appends one cluster to the meshlet streams: local vertex list, u8x3 triangles, culling
/// sphere and normal cone. `local` maps mesh vertices to cluster-local ones (kUnmapped outside).
[[nodiscard]] gpu::Meshlet appendMeshlet(runtime::MeshletSet& set, const CookedMesh& mesh,
                                         std::span<const std::uint32_t> indices,
                                         std::vector<std::uint32_t>& local) {
    const auto vertexOffset = static_cast<std::uint32_t>(set.vertices.size());
    std::vector<std::uint8_t> triangles(indices.size());
    for (std::size_t i = 0; i < indices.size(); ++i) {
        std::uint32_t& slot = local[indices[i]];
        if (slot == kUnmapped) {
            slot = static_cast<std::uint32_t>(set.vertices.size()) - vertexOffset;
            set.vertices.push_back(indices[i]);
        }
        triangles[i] = static_cast<std::uint8_t>(slot);
    }
    const std::span<std::uint32_t> meshletVertices = std::span(set.vertices).subspan(vertexOffset);
    for (const std::uint32_t v : meshletVertices) {
        local[v] = kUnmapped;
    }
    const std::size_t triangleCount = indices.size() / 3;
    meshopt_optimizeMeshlet(meshletVertices.data(), triangles.data(), triangleCount,
                            meshletVertices.size());
    const meshopt_Bounds b =
        meshopt_computeMeshletBounds(meshletVertices.data(), triangles.data(), triangleCount,
                                     positions(mesh.vertices), mesh.vertices.size(), kStride);
    const auto triangleOffset = static_cast<std::uint32_t>(set.triangles.size());
    for (std::size_t t = 0; t < triangleCount; ++t) {
        set.triangles.push_back(std::uint32_t{triangles[3 * t]} |
                                (std::uint32_t{triangles[(3 * t) + 1]} << 8U) |
                                (std::uint32_t{triangles[(3 * t) + 2]} << 16U));
    }
    return gpu::Meshlet{.center = {b.center[0], b.center[1], b.center[2]},
                        .radius = b.radius,
                        .coneApex = {b.cone_apex[0], b.cone_apex[1], b.cone_apex[2]},
                        .coneCutoff = b.cone_cutoff,
                        .coneAxis = {b.cone_axis[0], b.cone_axis[1], b.cone_axis[2]},
                        .vertexOffset = vertexOffset,
                        .triangleOffset = triangleOffset,
                        .vertexCount = static_cast<std::uint32_t>(meshletVertices.size()),
                        .triangleCount = static_cast<std::uint32_t>(triangleCount),
                        .padding = 0};
}

/// Moves the vertices `coarse` marks to the front (stable) and remaps every index list.
void reorderVertices(CookedMesh& mesh, const std::vector<bool>& coarse,
                     std::span<std::vector<std::uint32_t>* const> lists) {
    std::vector<std::uint32_t> remap(mesh.vertices.size());
    std::vector<gpu::MeshVertex> vertices;
    vertices.reserve(mesh.vertices.size());
    for (const bool first : {true, false}) {
        for (std::size_t v = 0; v < mesh.vertices.size(); ++v) {
            if (coarse[v] == first) {
                remap[v] = static_cast<std::uint32_t>(vertices.size());
                vertices.push_back(mesh.vertices[v]);
            }
        }
    }
    mesh.vertices = std::move(vertices);
    mesh.coarseVertexCount = static_cast<std::uint32_t>(std::ranges::count(coarse, true));
    for (std::vector<std::uint32_t>* list : lists) {
        for (std::uint32_t& index : *list) {
            index = remap[index];
        }
    }
}

/// Marks the vertices coarse-page data references: coarse clusters and BLAS LOD2-LOD3.
[[nodiscard]] std::vector<bool> coarseVertices(std::size_t vertexCount,
                                               std::span<const RawCluster> clusters,
                                               const BlasLods& blas, MeshPages pages,
                                               std::uint32_t lc) {
    std::vector<bool> coarse(vertexCount, pages == MeshPages::Single);
    for (const RawCluster& c : clusters) {
        if (isCoarse(c, lc)) {
            for (const std::uint32_t v : c.indices) {
                coarse[v] = true;
            }
        }
    }
    for (std::size_t i = kCoarseBlasLod; i < blas.size(); ++i) {
        for (const std::uint32_t v : blas[i].first) {
            coarse[v] = true;
        }
    }
    return coarse;
}

/// Cluster records, meshlet streams (coarse clusters first) and level ranges.
void appendClusters(CookedMesh& mesh, std::span<const RawCluster> clusters, std::uint32_t lc) {
    mesh.clusters.resize(clusters.size());
    mesh.meshlets.meshlets.resize(clusters.size());
    std::vector<std::uint32_t> local(mesh.vertices.size(), kUnmapped);
    for (const bool coarse : {true, false}) {
        for (std::size_t i = 0; i < clusters.size(); ++i) {
            if (isCoarse(clusters[i], lc) == coarse) {
                mesh.clusters[i] = clusters[i].lod;
                mesh.meshlets.meshlets[i] =
                    appendMeshlet(mesh.meshlets, mesh, clusters[i].indices, local);
            }
        }
        if (coarse) {
            mesh.coarseMeshletVertexCount =
                static_cast<std::uint32_t>(mesh.meshlets.vertices.size());
            mesh.coarseMeshletTriangleCount =
                static_cast<std::uint32_t>(mesh.meshlets.triangles.size());
        }
    }
    std::size_t i = 0;
    for (std::uint32_t level = 0; level <= runtime::cooked::kMaxClusterLevels; ++level) {
        while (i < clusters.size() && clusters[i].lod.level < level) {
            ++i;
        }
        mesh.levelBegin[level] = static_cast<std::uint32_t>(i);
    }
}

/// BLAS LOD records in LOD order; their indices with the coarse LODs first.
void appendBlasLods(CookedMesh& mesh, const BlasLods& blas, MeshPages pages) {
    mesh.blasLods.resize(blas.size());
    for (const bool coarse : {true, false}) {
        for (std::size_t i = 0; i < blas.size(); ++i) {
            if ((i >= kCoarseBlasLod || pages == MeshPages::Single) != coarse) {
                continue;
            }
            mesh.blasLods[i] = runtime::cooked::BlasLod{
                .indexOffset = static_cast<std::uint32_t>(mesh.blasLodIndices.size()),
                .indexCount = static_cast<std::uint32_t>(blas[i].first.size()),
                .error = blas[i].second};
            mesh.blasLodIndices.insert(mesh.blasLodIndices.end(), blas[i].first.begin(),
                                       blas[i].first.end());
        }
        if (coarse) {
            mesh.coarseBlasLodIndexCount = static_cast<std::uint32_t>(mesh.blasLodIndices.size());
        }
    }
}

/// A mesh with only its LOD0 triangle list and bounds.
[[nodiscard]] CookedMesh boundedMesh(std::vector<gpu::MeshVertex> vertices,
                                     std::vector<std::uint32_t> indices) {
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
    return mesh;
}

} // namespace

void splitLongEdges(std::vector<gpu::MeshVertex>& vertices, std::vector<std::uint32_t>& indices) {
    Vec3 lo{FLT_MAX, FLT_MAX, FLT_MAX};
    Vec3 hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const gpu::MeshVertex& v : vertices) {
        lo = {std::min(lo.x, v.position.x), std::min(lo.y, v.position.y),
              std::min(lo.z, v.position.z)};
        hi = {std::max(hi.x, v.position.x), std::max(hi.y, v.position.y),
              std::max(hi.z, v.position.z)};
    }
    const Vec3 size = hi - lo;
    const float limit = std::max(kLongEdge, kLongEdgeShare * std::sqrt(dot(size, size)));
    const auto squaredLength = [&](std::uint32_t a, std::uint32_t b) {
        const gpu::Float3& p = vertices[a].position;
        const gpu::Float3& q = vertices[b].position;
        const Vec3 d{q.x - p.x, q.y - p.y, q.z - p.z};
        return dot(d, d);
    };
    std::unordered_map<std::uint64_t, std::uint32_t> middles;
    for (std::size_t i = 0; i < indices.size();) {
        const std::array t{indices[i], indices[i + 1], indices[i + 2]};
        const std::array lengths{squaredLength(t[0], t[1]), squaredLength(t[1], t[2]),
                                 squaredLength(t[2], t[0])};
        const auto e =
            static_cast<std::size_t>(std::ranges::max_element(lengths) - lengths.begin());
        if (!(lengths[e] > limit * limit)) {
            i += 3;
            continue;
        }
        const std::uint32_t a = t[e];
        const std::uint32_t b = t[(e + 1) % 3];
        const std::uint32_t c = t[(e + 2) % 3];
        const auto [at, added] =
            middles.try_emplace(std::uint64_t{std::min(a, b)} << 32U | std::max(a, b),
                                static_cast<std::uint32_t>(vertices.size()));
        if (added) {
            vertices.push_back(middle(vertices[a], vertices[b]));
        }
        const std::uint32_t m = at->second;
        std::ranges::copy(std::array{a, m, c}, indices.begin() + static_cast<std::ptrdiff_t>(i));
        indices.insert(indices.end(), {m, b, c});
    }
}

Result<CookedMesh> cookMesh(std::vector<gpu::MeshVertex> vertices,
                            std::vector<std::uint32_t> indices, MeshPages pages) {
    // Vertex cache order, then fetch order (remaps vertices in place).
    meshopt_optimizeVertexCache(indices.data(), indices.data(), indices.size(), vertices.size());
    const std::size_t unique = meshopt_optimizeVertexFetch(
        vertices.data(), indices.data(), indices.size(), vertices.data(), vertices.size(), kStride);
    vertices.resize(unique);

    CookedMesh mesh = boundedMesh(std::move(vertices), std::move(indices));

    std::vector<RawCluster> clusters = buildClusters(mesh.vertices, mesh.indices);
    if (auto checked = checkDag(clusters); !checked) {
        return std::unexpected(checked.error());
    }
    auto blas = simplifyBlasLods(mesh.vertices, mesh.indices);

    // Pages (docs/geometry.md §3.3); a single-page mesh keeps everything coarse.
    const std::uint32_t lc =
        pages == MeshPages::Single ? 0 : coarseLevel(clusters, mesh.indices.size());
    std::vector<std::vector<std::uint32_t>*> lists{&mesh.indices};
    for (RawCluster& c : clusters) {
        lists.push_back(&c.indices);
    }
    for (auto& lod : blas) {
        lists.push_back(&lod.first);
    }
    reorderVertices(mesh, coarseVertices(mesh.vertices.size(), clusters, blas, pages, lc), lists);
    appendClusters(mesh, clusters, lc);
    appendBlasLods(mesh, blas, pages);
    return mesh;
}

CookedMesh cookSkinnedMesh(std::vector<gpu::MeshVertex> vertices,
                           std::vector<gpu::SkinInfluence> influences,
                           std::vector<std::uint32_t> indices) {
    KAGAMI_ASSERT(influences.size() == vertices.size(), "one influence per vertex");
    meshopt_optimizeVertexCache(indices.data(), indices.data(), indices.size(), vertices.size());
    std::vector<std::uint32_t> remap(vertices.size());
    const std::size_t unique = meshopt_optimizeVertexFetchRemap(remap.data(), indices.data(),
                                                                indices.size(), vertices.size());
    meshopt_remapIndexBuffer(indices.data(), indices.data(), indices.size(), remap.data());
    meshopt_remapVertexBuffer(vertices.data(), vertices.data(), vertices.size(), kStride,
                              remap.data());
    meshopt_remapVertexBuffer(influences.data(), influences.data(), influences.size(),
                              sizeof(gpu::SkinInfluence), remap.data());
    vertices.resize(unique);
    influences.resize(unique);

    CookedMesh mesh = boundedMesh(std::move(vertices), std::move(indices));
    mesh.influences = std::move(influences);
    mesh.meshlets = runtime::buildMeshlets(mesh.vertices, mesh.indices);
    for (const gpu::Meshlet& m : mesh.meshlets.meshlets) {
        const Vec3 center{m.center.x, m.center.y, m.center.z};
        mesh.clusters.push_back(Cluster{.center = center,
                                        .radius = m.radius,
                                        .error = 0.0F,
                                        .parentCenter = center,
                                        .parentRadius = m.radius,
                                        .parentError = FLT_MAX,
                                        .level = 0});
    }
    mesh.levelBegin.fill(static_cast<std::uint32_t>(mesh.clusters.size()));
    mesh.levelBegin.front() = 0;
    mesh.coarseVertexCount = static_cast<std::uint32_t>(mesh.vertices.size());
    mesh.coarseMeshletVertexCount = static_cast<std::uint32_t>(mesh.meshlets.vertices.size());
    mesh.coarseMeshletTriangleCount = static_cast<std::uint32_t>(mesh.meshlets.triangles.size());
    return mesh;
}

} // namespace kagami::cooker

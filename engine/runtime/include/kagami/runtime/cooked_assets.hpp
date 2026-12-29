// SPDX-License-Identifier: Apache-2.0
#pragma once

// Cooked meshes (.kmesh), models (.kmodel) and IES profiles (.kies) (docs/data_model.md §4), and
// the meshlet builder shared by the cooker and runtime-generated geometry, so the renderer only
// ever uploads prebuilt meshlets.

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/cooked.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace kagami::runtime {

struct MeshletSet {
    std::vector<gpu::Meshlet> meshlets;
    std::vector<std::uint32_t> vertices;  ///< Mesh vertex index per meshlet vertex.
    std::vector<std::uint32_t> triangles; ///< u8x3 meshlet-local triangles, one per uint32.
};

/// Meshlets within gpu::kMeshletMaxVertices / kMeshletMaxTriangles, with culling bounds.
[[nodiscard]] MeshletSet buildMeshlets(std::span<const gpu::MeshVertex> vertices,
                                       std::span<const std::uint32_t> indices);

/// A .kmesh (docs/geometry.md §3): the cluster LOD hierarchy, BLAS LODs and their two pages.
/// Every stream holds its coarse-page elements first (the `coarse*` counts), then the fine page's.
/// Coarse-page data references only coarse vertices.
struct CookedMesh {
    Vec3 boundsMin;
    Vec3 boundsMax;
    std::vector<gpu::MeshVertex> vertices;
    std::vector<gpu::SkinInfluence> influences; ///< One per vertex of a skinned mesh, else empty.
    std::vector<std::uint32_t> indices;         ///< LOD0 triangle list (BLAS LOD0), fine page.
    /// Sorted by level; clusters[i] is drawn as meshlets.meshlets[i].
    std::vector<cooked::Cluster> clusters;
    MeshletSet meshlets;
    /// First cluster of each level; the last entry is the cluster count.
    std::array<std::uint32_t, cooked::kMaxClusterLevels + 1> levelBegin{};
    std::vector<cooked::BlasLod> blasLods; ///< BLAS LOD1 to LOD3.
    std::vector<std::uint32_t> blasLodIndices;
    std::uint32_t coarseVertexCount = 0;
    std::uint32_t coarseMeshletVertexCount = 0;
    std::uint32_t coarseMeshletTriangleCount = 0;
    std::uint32_t coarseBlasLodIndexCount = 0;
    std::uint64_t finePageOffset = 0; ///< In the file (readCookedMesh).

    /// Whether the fine page can stream: it holds clusters, LOD0 and exactly BLAS LOD1.
    /// Emissive meshes are cooked with every vertex in the coarse page.
    [[nodiscard]] bool streamable() const noexcept {
        return coarseVertexCount < vertices.size() && blasLods.size() == 3 &&
               blasLods[0].indexOffset == coarseBlasLodIndexCount &&
               blasLods[0].indexOffset + blasLods[0].indexCount == blasLodIndices.size();
    }
};

/// The level-0 clusters as a self-contained meshlet set: the LOD0 geometry.
[[nodiscard]] MeshletSet lod0Meshlets(const CookedMesh& mesh);
/// The renderer's LOD record of each cluster (renderer::MeshData::clusterLods).
[[nodiscard]] std::vector<gpu::ClusterLod> clusterLods(const CookedMesh& mesh);
/// BLAS LOD1 onwards (renderer::MeshData::blasLods), viewing `mesh.blasLodIndices`.
[[nodiscard]] std::vector<renderer::BlasLodData> blasLods(const CookedMesh& mesh);

[[nodiscard]] std::vector<std::byte> writeCookedMesh(const CookedMesh& mesh);
[[nodiscard]] Result<CookedMesh> readCookedMesh(std::span<const std::byte> bytes);

struct CookedModel {
    Vec3 boundsMin;
    Vec3 boundsMax;
    std::vector<cooked::Material> materials;
    std::vector<cooked::Part> parts; ///< Part::material indexes `materials`.
    /// Toon parameters (RFC 0003 §3.1), at most one per material, sorted by material.
    std::vector<cooked::ToonMaterial> toon;
    Guid animation; ///< The .kanim of the parts' skins; null when every part is rigid.
    std::uint32_t headSkin = cooked::kNoSkin; ///< Of `animation` (cooked::ModelHeader).
};

/// Checks the documented ranges of one toon record (cooked::ToonMaterial); the cooker applies it
/// to imported and overridden values, the reader to every record it loads.
[[nodiscard]] Result<void> validateToon(const cooked::ToonMaterial& toon);

[[nodiscard]] std::vector<std::byte> writeCookedModel(const CookedModel& model);
[[nodiscard]] Result<CookedModel> readCookedModel(std::span<const std::byte> bytes);

/// A cooked IES profile (.kies, docs/rendering.md §3.5).
struct CookedLightProfile {
    float peakCandela = 0.0F;
    float solidAngle = 0.0F; ///< Integral of candela / peak over the sphere, steradians.
    /// kLightProfileWidth x kLightProfileHeight R16F texels of candela / peak, rows by theta.
    std::vector<std::byte> texels;
};

[[nodiscard]] std::vector<std::byte> writeCookedLightProfile(const CookedLightProfile& profile);
[[nodiscard]] Result<CookedLightProfile> readCookedLightProfile(std::span<const std::byte> bytes);

/// A cooked environment map (.kenv, docs/data_model.md §4).
struct CookedEnvironment {
    Guid image; ///< cooked::EnvironmentHeader::image.
    float radianceScale = 1.0F;
    /// gpu::kEnvironmentTableWidth x gpu::kEnvironmentTableHeight: mean luminance of a cell times
    /// its solid angle.
    std::vector<float> weights;
};

[[nodiscard]] std::vector<std::byte> writeCookedEnvironment(const CookedEnvironment& environment);
[[nodiscard]] Result<CookedEnvironment> readCookedEnvironment(std::span<const std::byte> bytes);

/// A standalone cooked material (.kmat, RFC 0006 §2 F8).
struct CookedMaterial {
    cooked::Material material;
    /// Optional toon shading parameters (RFC 0003 §3.1); material index is always 0.
    std::optional<cooked::ToonMaterial> toon;
};

[[nodiscard]] std::vector<std::byte> writeCookedMaterial(const CookedMaterial& material);
[[nodiscard]] Result<CookedMaterial> readCookedMaterial(std::span<const std::byte> bytes);

} // namespace kagami::runtime

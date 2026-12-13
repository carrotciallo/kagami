// SPDX-License-Identifier: Apache-2.0
#pragma once

// Cooked meshes (.kmesh), models (.kmodel) and IES profiles (.kies) (docs/data_model.md §4), and
// the meshlet builder shared by the cooker and runtime-generated geometry, so the renderer only
// ever uploads prebuilt meshlets.

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>
#include <kagami/runtime/cooked.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <cstddef>
#include <cstdint>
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

struct CookedMesh {
    Vec3 boundsMin;
    Vec3 boundsMax;
    std::vector<gpu::MeshVertex> vertices;
    std::vector<std::uint32_t> indices; ///< LOD0 triangle list.
    MeshletSet meshlets;
    std::vector<cooked::Cluster> clusters;
    std::vector<std::uint32_t> clusterIndices;
    std::vector<cooked::BlasLod> blasLods;
    std::vector<std::uint32_t> blasLodIndices;
};

[[nodiscard]] std::vector<std::byte> writeCookedMesh(const CookedMesh& mesh);
[[nodiscard]] Result<CookedMesh> readCookedMesh(std::span<const std::byte> bytes);

struct CookedModel {
    Vec3 boundsMin;
    Vec3 boundsMax;
    std::vector<cooked::Material> materials;
    std::vector<cooked::Part> parts; ///< Part::material indexes `materials`.
    /// Toon parameters (RFC 0003 §3.1), at most one per material, sorted by material.
    std::vector<cooked::ToonMaterial> toon;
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

} // namespace kagami::runtime

// SPDX-License-Identifier: Apache-2.0
// TLAS residency (docs/geometry.md §5.1): per instance, the BLAS LOD its rays hit, or its absence
// from the TLAS, from its distance and size alone. Coarser BLAS LODs are created on first use.

#include "renderer_impl.hpp"

#include <kagami/core/math.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

namespace kagami::renderer {
namespace {

/// Coarsening and dropping happen this factor past the threshold that refines and re-adds.
constexpr float kHysteresis = 1.15F;
/// Frames a tier holds before the instance may coarsen or leave the TLAS.
constexpr std::uint32_t kMinHold = 30;
/// Instances at least this large (meters of bounding radius: shells, terrain tiles) stay at LOD0
/// in the TLAS *(calibrate)*.
constexpr float kPinnedRadius = 16.0F;
/// Triangles of BLAS LODs created (and so built) per frame; more requests wait for later frames
/// and their instances keep their current LOD. RADV builds about 27 k triangles per ms
/// (PreferFastTrace, RX 7900 XT), so this is the 0.5 ms budget (docs/geometry.md §5.2). The first
/// request of a frame is always created, so one LOD larger than the budget still builds.
constexpr std::uint64_t kBlasLodTrianglesPerFrame = std::uint64_t{1} << 14U;

[[nodiscard]] float maxScale(const Vec3& s) {
    return std::max({std::abs(s.x), std::abs(s.y), std::abs(s.z)});
}

} // namespace

Renderer::Impl::RtView Renderer::Impl::rtView(const FrameDesc& frame) const {
    // The reference traces LOD0, the surface it rasterizes.
    if (frame.rtLodPixels <= 0.0F || frame.accumulation == Accumulation::Converge) {
        return {};
    }
    // The allocated extent, so that dynamic resolution never changes a tier.
    return RtView{.lodScale =
                      static_cast<float>(allocExtent.height) /
                      (2.0F * std::tan(0.5F * frame.camera.verticalFov) * frame.rtLodPixels),
                  .nearPlane = frame.camera.nearPlane,
                  .dropAngle = frame.rtDropAngle,
                  .budget = kBlasLodTrianglesPerFrame};
}

std::optional<std::uint32_t> Renderer::Impl::traceLod(std::size_t index, const InstanceDesc& desc,
                                                      MeshResource& mesh, bool pinned, RtView& rt,
                                                      const Vec3d& origin) {
    if (rtTiers.size() <= index) {
        rtTiers.resize(index + 1);
    }
    RtTier& tier = rtTiers[index];
    const std::uint64_t key = (std::uint64_t{desc.entity} << 32U) | desc.mesh.index();
    if (tier.key != key) {
        tier = RtTier{.key = key, .held = kMinHold}; // a new instance picks its tier at once
    }
    tier.held = std::min(tier.held + 1, kMinHold);
    const float scale = maxScale(desc.current.scale);
    const float radius = mesh.record.boundsRadius * scale;
    if (rt.lodScale == 0.0F || pinned || radius >= kPinnedRadius) {
        tier = RtTier{.key = key, .held = tier.held};
        return 0;
    }
    const gpu::Float3 c = mesh.record.boundsCenter;
    const Vec3 offset =
        rotate(desc.current.rotation, {c.x * desc.current.scale.x, c.y * desc.current.scale.y,
                                       c.z * desc.current.scale.z});
    const Vec3 t = toCameraRelative(desc.current.position, origin);
    const float distance = length(Vec3{offset.x + t.x, offset.y + t.y, offset.z + t.z});

    // Drop: the bounding sphere's angular radius.
    const float angle = radius / std::max(distance, rt.nearPlane);
    bool resident = angle * (tier.resident ? kHysteresis : 1.0F) >= rt.dropAngle;
    if (!resident && tier.resident && tier.held < kMinHold) {
        resident = true;
    }
    // LOD: the coarsest whose error projects to at most the threshold at the nearest distance.
    // Errors grow with the LOD (addMesh), so the first that fails ends the search.
    const float nearest = std::max(distance - radius, rt.nearPlane);
    std::uint32_t lod = 0;
    for (std::uint32_t j = 1; j < mesh.blasLodCount; ++j) {
        const float margin = j > tier.lod ? kHysteresis : 1.0F;
        if (scale * mesh.blas[j].error * rt.lodScale * margin > nearest) {
            break;
        }
        lod = j;
    }
    if (lod > tier.lod && tier.held < kMinHold) {
        lod = tier.lod;
    }
    if (mesh.blas[lod].state == BlasState::Absent && rt.budget > 0) {
        // Created now, built by this frame before its TLAS.
        rt.budget -= std::min<std::uint64_t>(rt.budget, mesh.blas[lod].triangles.triangleCount);
        if (createBlas(mesh, lod)) {
            pendingBlas.push_back(BlasRef{.mesh = desc.mesh, .lod = lod});
        }
    }
    // Without the wanted structure, coarsening waits and refining takes the next finer one that
    // exists (LOD0 always does).
    while (mesh.blas[lod].state == BlasState::Absent) {
        lod = lod > tier.lod ? tier.lod : lod - 1;
    }
    if (lod != tier.lod) {
        tier.lod = lod;
        tier.held = 0;
    }
    if (resident != tier.resident) {
        tier.resident = resident;
        tier.held = 0;
    }
    return tier.resident ? std::optional(tier.lod) : std::nullopt;
}

Result<void> Renderer::Impl::createBlas(MeshResource& mesh, std::uint32_t lod) const {
    BlasLevel& level = mesh.blas[lod];
    auto blas =
        device->createBlas(rhi::BlasDesc{.geometries = std::span(&level.triangles, 1),
                                         .flags = rhi::AccelerationStructureFlags::PreferFastTrace |
                                                  rhi::AccelerationStructureFlags::AllowCompaction,
                                         .debugName = mesh.name});
    if (!blas) {
        return std::unexpected(blas.error());
    }
    level.handle = *blas;
    level.state = BlasState::Pending;
    return {};
}

} // namespace kagami::renderer

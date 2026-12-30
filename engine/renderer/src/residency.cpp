// SPDX-License-Identifier: Apache-2.0
// TLAS residency (docs/geometry.md §5.1): per instance, the BLAS LOD its rays hit, or its absence
// from the TLAS, from its distance and size alone. BLAS LODs besides the mesh's base one are
// created on first use and stay while the AccelerationStructures budget holds them, the angularly
// largest first (§5.2).

#include "renderer_impl.hpp"

#include <kagami/core/assert.hpp>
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
/// An existing BLAS LOD yields only to one this much more urgent, so that two of about equal
/// priority do not take turns.
constexpr float kKeepBias = 1.25F;
/// Per frame without a need, the priority of a BLAS LOD falls by this factor: a tenth after 2 s
/// at 60 Hz.
constexpr float kPriorityDecay = 0.98F;

[[nodiscard]] float maxScale(const Vec3& s) {
    return std::max({std::abs(s.x), std::abs(s.y), std::abs(s.z)});
}

/// The coarsest LOD whose error, `scale` pixels per meter at 1 m, projects to at most the threshold
/// at the `nearest` distance. Errors grow with the LOD (addMesh), so the first that fails ends the
/// search.
[[nodiscard]] std::uint32_t coarsestLod(const MeshResource& mesh, float scale, float nearest,
                                        std::uint32_t current) {
    std::uint32_t lod = 0;
    for (std::uint32_t j = 1; j < mesh.blasLodCount; ++j) {
        const float margin = j > current ? kHysteresis : 1.0F;
        if (mesh.blas.at(j).error * scale * margin > nearest) {
            break;
        }
        lod = j;
    }
    return lod;
}

/// `lod`, or without its structure: coarsening waits at the `current` LOD, refining takes the next
/// finer one that exists, and after its fine page left a mesh takes the next coarser one. A mesh
/// always has its LOD0, or without the fine page the finest LOD of the coarse one.
[[nodiscard]] std::uint32_t existingLod(const MeshResource& mesh, std::uint32_t lod,
                                        std::uint32_t current) {
    const auto exists = [&mesh](std::uint32_t j) {
        return mesh.blas.at(j).state != BlasState::Absent;
    };
    if (exists(lod)) {
        return lod;
    }
    if (lod > current && exists(current)) {
        return current;
    }
    for (std::uint32_t j = lod; j > 0; --j) {
        if (exists(j - 1)) {
            return j - 1;
        }
    }
    while (!exists(lod)) {
        ++lod;
        KAGAMI_ASSERT(lod < mesh.blasLodCount, "a mesh without a BLAS");
    }
    return lod;
}

/// Turns the needs noted since the last fit into priorities and lists, in scratchBlasItems, the
/// LODs that exist or are wanted, besides the base one. Returns the bytes of those being built or
/// compacted, which stay this frame.
[[nodiscard]] std::uint64_t collectBlas(Renderer::Impl& r, MeshId id, MeshResource& mesh) {
    GpuStats::Residency& stats = r.streaming.accelerationStructures;
    std::uint64_t busy = 0;
    for (std::uint32_t lod = 0; lod < mesh.blasLodCount; ++lod) {
        if (lod == mesh.baseBlas()) {
            continue;
        }
        BlasLevel& level = mesh.blas[lod];
        const float need = std::exchange(level.need, 0.0F);
        const bool wanted = need > 0.0F;
        level.priority = wanted ? need : level.priority * kPriorityDecay;
        level.fit = false;
        const bool exists = level.state != BlasState::Absent;
        stats.residentBytes += exists ? level.bytes : 0;
        stats.wantedBytes += wanted ? level.bytes : 0;
        stats.missing += wanted && !exists ? 1U : 0U;
        if (exists && level.state != BlasState::Built) {
            level.fit = true;
            busy += level.bytes;
        } else if ((exists || wanted) && lod >= mesh.finestBlas()) {
            r.scratchBlasItems.push_back(
                {.mesh = id, .lod = lod, .priority = level.priority * (exists ? kKeepBias : 1.0F)});
        }
    }
    return busy;
}

/// Marks the most urgent of scratchBlasItems that fit into `room`. Returns what they leave of it.
[[nodiscard]] std::uint64_t fitBlas(Renderer::Impl& r, std::uint64_t room) {
    std::ranges::stable_sort(r.scratchBlasItems, std::ranges::greater{},
                             &ResidencyState::BlasItem::priority);
    for (const ResidencyState::BlasItem& item : r.scratchBlasItems) {
        MeshResource& mesh = *r.meshes.get(item.mesh);
        // A LOD of the fine page that does not fit passes its place to the next coarser one.
        for (std::uint32_t j = item.lod; j < std::max(item.lod + 1, mesh.baseBlas()); ++j) {
            BlasLevel& level = mesh.blas[j];
            if (level.fit || level.bytes <= room) {
                room -= level.fit ? 0 : level.bytes;
                level.fit = true;
                break;
            }
        }
    }
    return room;
}

} // namespace

Renderer::Impl::RtView Renderer::Impl::rtView(const FrameDesc& frame) const {
    // The allocated extent, so that dynamic resolution never changes a tier. The reference
    // rasterizes and traces LOD0.
    const float pixels = static_cast<float>(allocExtent.height) /
                         (2.0F * std::tan(0.5F * equivalentFov(frame.camera)));
    const auto scale = [&](float threshold) {
        return threshold > 0.0F && frame.accumulation != Accumulation::Converge ? pixels / threshold
                                                                                : 0.0F;
    };
    const bool orthographic = frame.camera.orthographicHeight > 0.0F;
    return RtView{.lodScale = scale(frame.rtLodPixels),
                  .rasterScale = scale(frame.lodPixels),
                  .nearest =
                      orthographic ? orthographicDistance(frame.camera) : frame.camera.nearPlane,
                  .axis = orthographic ? rotate(frame.camera.rotation, {0.0F, 0.0F, 1.0F}) : Vec3{},
                  .dropAngle = frame.rtDropAngle,
                  .budget = kBlasLodTrianglesPerFrame};
}

std::optional<std::uint32_t> Renderer::Impl::traceLod(std::size_t index, const InstanceDesc& desc,
                                                      MeshResource& mesh, bool pinned, bool level0,
                                                      RtView& rt, const Vec3d& origin) {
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
    pinned = pinned || rt.lodScale == 0.0F || radius >= kPinnedRadius;
    if (pinned && !mesh.paging) {
        tier = RtTier{.key = key, .held = tier.held};
        return 0;
    }
    const gpu::Float3 c = mesh.record.boundsCenter;
    const Vec3 offset =
        rotate(desc.current.rotation, {c.x * desc.current.scale.x, c.y * desc.current.scale.y,
                                       c.z * desc.current.scale.z});
    const Vec3 t = toCameraRelative(desc.current.position, origin);
    const Vec3 at{offset.x + t.x, offset.y + t.y, offset.z + t.z};
    const float along = dot(at, rt.axis);
    const float distance = length(
        Vec3{at.x - (along * rt.axis.x), at.y - (along * rt.axis.y), at.z - (along * rt.axis.z)});

    // Drop: the bounding sphere's angular radius.
    const float angle = radius / std::max(distance, rt.nearest);
    bool resident = pinned || angle * (tier.resident ? kHysteresis : 1.0F) >= rt.dropAngle;
    if (!resident && tier.resident && tier.held < kMinHold) {
        resident = true;
    }
    const float nearest = std::max(distance - radius, rt.nearest);
    std::uint32_t lod = pinned ? 0 : coarsestLod(mesh, scale * rt.lodScale, nearest, tier.lod);
    if (lod > tier.lod && tier.held < kMinHold) {
        lod = tier.lod;
    }
    if (mesh.paging) {
        // docs/geometry.md §6.2: the raster cut needs the fine page while the parent of some fine
        // cluster can project to more than the threshold, wherever the camera looks.
        const float cut = std::max(distance - (mesh.paging->fineRadius * scale), rt.nearest);
        const bool raster = level0 || rt.rasterScale == 0.0F ||
                            mesh.paging->maxFineParentError * scale * rt.rasterScale > cut;
        if (raster || (resident && lod < kFineBlasLods)) {
            mesh.paging->need = std::max(mesh.paging->need, angle);
        }
    }
    lod = std::max(lod, mesh.finestBlas());
    if (resident) {
        wantBlas(desc.mesh, mesh, lod, angle, rt);
    }
    lod = existingLod(mesh, lod, tier.lod);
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

void Renderer::Impl::wantBlas(MeshId id, MeshResource& mesh, std::uint32_t lod, float angle,
                              RtView& rt) {
    mesh.blas[lod].need = std::max(mesh.blas[lod].need, angle);
    // Without room for it, the next coarser one of the fine page.
    while (!provideBlas(id, mesh, lod, rt) && lod + 1 < mesh.baseBlas()) {
        ++lod;
    }
}

bool Renderer::Impl::provideBlas(MeshId id, MeshResource& mesh, std::uint32_t lod, RtView& rt) {
    const BlasLevel& level = mesh.blas[lod];
    if (level.state != BlasState::Absent) {
        return true;
    }
    if (rt.budget == 0 || (!level.fit && level.bytes > streaming.blasRoom) ||
        !replacementFits(*device, rhi::MemoryCategory::AccelerationStructures, level.bytes)) {
        return false; // the last until retired structures are refunded (§6.1)
    }
    // Created now, built by this frame before its TLAS.
    rt.budget -= std::min<std::uint64_t>(rt.budget, level.triangles.triangleCount);
    if (!createBlas(mesh, lod)) {
        ++streaming.accelerationStructures.failedAllocations;
        return false;
    }
    if (!level.fit) {
        streaming.blasRoom -= level.bytes;
    }
    pendingBlas.push_back(BlasRef{.mesh = id, .lod = lod});
    return true;
}

void Renderer::Impl::updateBlasResidency() {
    std::vector<ResidencyState::BlasItem>& items = scratchBlasItems;
    items.clear();
    std::uint64_t busy = 0;
    for (const MeshId id : meshOrder) {
        busy += collectBlas(*this, id, *meshes.get(id));
    }
    GpuStats::Residency& stats = streaming.accelerationStructures;
    // The sources of this frame's compactions retire once it is submitted.
    std::uint64_t sources = 0;
    for (const Compaction& compaction : compactions) {
        sources += blasLevel(compaction.blas).buildBytes;
    }
    const std::uint64_t room = streamingRoom(*device, rhi::MemoryCategory::AccelerationStructures,
                                             stats.residentBytes + sources);
    streaming.blasRoom = fitBlas(*this, room - std::min(room, busy));
    for (const ResidencyState::BlasItem& item : items) {
        MeshResource& mesh = *meshes.get(item.mesh);
        const BlasLevel& level = mesh.blas[item.lod];
        if (!level.fit && level.state != BlasState::Absent) {
            dropBlas(item.mesh, mesh, item.lod);
            ++stats.evicted;
        }
    }
}

void Renderer::Impl::dropBlas(MeshId id, MeshResource& mesh, std::uint32_t lod) {
    BlasLevel& level = mesh.blas[lod];
    if (level.state == BlasState::Absent) {
        return;
    }
    KAGAMI_ASSERT(level.state == BlasState::Built, "a BLAS in use by this frame's builds");
    std::erase(compactQueue, BlasRef{.mesh = id, .lod = lod});
    device->destroyAccelerationStructure(std::exchange(level.handle, {}));
    level.bytes = level.buildBytes;
    level.state = BlasState::Absent;
}

BlasLevel& Renderer::Impl::blasLevel(BlasRef ref) {
    return ref.batch != kNoIndex ? staticBatches.batches[ref.batch].level
                                 : meshes.get(ref.mesh)->blas.at(ref.lod);
}

Result<void> Renderer::Impl::createBlas(MeshResource& mesh, std::uint32_t lod) const {
    BlasLevel& level = mesh.blas[lod];
    auto blas = device->createBlas(blasDesc(level, mesh.name));
    if (!blas) {
        return std::unexpected(blas.error());
    }
    level.handle = *blas;
    level.state = BlasState::Pending;
    return {};
}

} // namespace kagami::renderer

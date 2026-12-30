// SPDX-License-Identifier: Apache-2.0
// Static batches (docs/geometry.md §5.3): one BLAS over many meshes that never move. The boxes of
// the walls, windows and shelves of a building overlap, so that a ray enters tens of instances to
// find one hit; in a common BLAS it descends one tree over all their triangles. Shaders find the
// instance of a hit through FrameConstants::traceInstances.

#include "renderer_impl.hpp"

#include <kagami/core/math.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <numbers>
#include <numeric>
#include <span>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kagami::renderer {
namespace {

/// Frames without a change of the unbatched stationary instances before they are batched: a level
/// that still loads would rebuild its batches over and over.
constexpr std::uint32_t kSettleFrames = 8;
/// Triangles of one batch. RADV builds about 27 k triangles per ms and needs about 100 B of scratch
/// memory for each. Rays in the Bistro cost a quarter more with eight batches, whose boxes overlap.
constexpr std::uint64_t kMaxBatchTriangles = std::uint64_t{5} << 20U;
/// Newcomers wait until they have this share of the triangles in batches.
constexpr std::uint64_t kNewcomerShare = 8;
/// A mesh with more triangles than this in all of its instances stays instanced: batches hold a
/// copy of its triangles for each.
constexpr std::uint64_t kMaxCopies = std::uint64_t{1} << 18U;

using Loose = StaticBatches::Loose;

struct Bounds {
    Vec3d lo;
    Vec3d hi;
};

[[nodiscard]] Bounds centerBounds(std::span<const Loose> part) {
    Bounds b{.lo = part.front().center, .hi = part.front().center};
    for (const Loose& l : part) {
        b.lo = {std::min(b.lo.x, l.center.x), std::min(b.lo.y, l.center.y),
                std::min(b.lo.z, l.center.z)};
        b.hi = {std::max(b.hi.x, l.center.x), std::max(b.hi.y, l.center.y),
                std::max(b.hi.z, l.center.z)};
    }
    return b;
}

[[nodiscard]] std::uint64_t triangleSum(std::span<const Loose> part) {
    return std::transform_reduce(part.begin(), part.end(), std::uint64_t{0}, std::plus{},
                                 [](const Loose& l) { return std::uint64_t{l.triangles}; });
}

/// Sorts `part` along the longest axis of its centers; returns how many members hold the first
/// half of its triangles.
[[nodiscard]] std::size_t halve(std::span<Loose> part, std::uint64_t triangles) {
    const auto [lo, hi] = centerBounds(part);
    const Vec3d size{hi.x - lo.x, hi.y - lo.y, hi.z - lo.z};
    double Vec3d::* axis = size.y >= size.z ? &Vec3d::y : &Vec3d::z;
    if (size.x >= size.y && size.x >= size.z) {
        axis = &Vec3d::x;
    }
    std::ranges::stable_sort(part, {}, [axis](const Loose& l) { return l.center.*axis; });
    std::uint64_t before = 0;
    std::size_t middle = 0;
    while (middle + 1 < part.size() && (middle == 0 || 2 * before < triangles)) {
        before += part[middle++].triangles;
    }
    return middle;
}

/// Adds the members of `part` as a batch still to be built.
void addBatch(StaticBatches& all, std::span<const Loose> part, std::uint64_t triangles) {
    const auto [lo, hi] = centerBounds(part);
    const auto free =
        std::ranges::find_if(all.batches, [](const StaticBatch& b) { return b.members.empty(); });
    const auto index = static_cast<std::uint32_t>(free - all.batches.begin());
    StaticBatch& batch = free == all.batches.end() ? all.batches.emplace_back() : *free;
    batch.origin = {0.5 * (lo.x + hi.x), 0.5 * (lo.y + hi.y), 0.5 * (lo.z + hi.z)};
    batch.triangles = triangles;
    // Boxes fit walls along the axes of the BLAS; a street at an angle to the world's fills it with
    // boxes that are nearly empty.
    BoxAreas boxes{};
    for (const Loose& l : part) {
        std::ranges::transform(boxes, l.boxes, boxes.begin(), std::plus{});
    }
    const auto best = static_cast<float>(std::ranges::min_element(boxes) - boxes.begin());
    batch.turn = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, -0.5F * std::numbers::pi_v<float> * best /
                                                           static_cast<float>(boxes.size()));
    for (const Loose& l : part) {
        all.members.emplace(
            l.key, StaticBatches::Ref{.batch = index,
                                      .member = static_cast<std::uint32_t>(batch.members.size())});
        batch.members.push_back(l.member);
    }
    batch.found.assign(batch.members.size(), kNoIndex);
}

/// Halves `members` until each part is one batch, and adds those.
void split(StaticBatches& all, std::span<Loose> members) {
    std::vector<std::span<Loose>> parts{members};
    while (!parts.empty()) {
        const std::span<Loose> part = parts.back();
        parts.pop_back();
        const std::uint64_t triangles = triangleSum(part);
        if (triangles <= kMaxBatchTriangles || part.size() == 1) {
            addBatch(all, part, triangles);
            continue;
        }
        const std::size_t middle = halve(part, triangles);
        parts.push_back(part.subspan(middle));
        parts.push_back(part.first(middle));
    }
}

/// Adds MeshResource::boxes of a mesh at `p`, unless the mesh does not stand upright.
[[nodiscard]] BoxAreas turnedBoxes(const BoxAreas& boxes, const Placement& p) {
    if (rotate(p.rotation, {0.0F, 1.0F, 0.0F}).y < 0.999F) {
        return {};
    }
    // Turning the frame by -90 degrees changes nothing, so a mesh turned by some steps has the
    // areas of as many steps on.
    constexpr std::size_t kSteps = std::tuple_size_v<BoxAreas>;
    const Vec3 x = rotate(p.rotation, {1.0F, 0.0F, 0.0F});
    const float quarters = std::atan2(-x.z, x.x) * 2.0F / std::numbers::pi_v<float>;
    const float steps = (quarters - std::floor(quarters)) * static_cast<float>(kSteps);
    const auto whole = static_cast<std::size_t>(steps);
    const float part = steps - static_cast<float>(whole);
    BoxAreas turned{};
    for (std::size_t i = 0; i < kSteps; ++i) {
        turned.at(i) =
            std::abs(p.scale.x * p.scale.z) *
            std::lerp(boxes.at((i + whole) % kSteps), boxes.at((i + whole + 1) % kSteps), part);
    }
    return turned;
}

/// This frame traces the members of `batch` on their own.
void leaveAlone(StaticBatches& all, const StaticBatch& batch) {
    std::ranges::copy_if(batch.found, std::back_inserter(all.alone),
                         [](std::uint32_t index) { return index != kNoIndex; });
}

} // namespace

void Renderer::Impl::beginBatches() {
    for (StaticBatch& batch : staticBatches.batches) {
        std::ranges::fill(batch.found, kNoIndex);
        batch.foundCount = 0;
    }
    staticBatches.loose.clear();
    staticBatches.alone.clear();
}

bool Renderer::Impl::restless(std::uint64_t key, bool moving) {
    if (moving) {
        staticBatches.restless.insert(key);
    }
    return staticBatches.restless.contains(key);
}

bool Renderer::Impl::joinBatch(std::uint64_t key, const InstanceDesc& desc, MeshResource& mesh,
                               bool opaque, std::uint32_t index) {
    if (mesh.paging) {
        // Batches hold LOD0. The page is wanted wherever the camera is, after all that need it now.
        mesh.paging->need = std::max(mesh.paging->need, 1e-6F);
    }
    if (mesh.finestBlas() != 0) {
        return false;
    }
    const auto at = staticBatches.members.find(key);
    if (at == staticBatches.members.end()) {
        const Vec3& s = desc.current.scale;
        const Vec3& c = mesh.boundsCenter;
        const Vec3 center = rotate(desc.current.rotation, {c.x * s.x, c.y * s.y, c.z * s.z});
        const Vec3d& at0 = desc.current.position;
        staticBatches.loose.push_back(
            {.key = key,
             .member = {.mesh = desc.mesh, .placement = desc.current, .opaque = opaque},
             .center = {at0.x + center.x, at0.y + center.y, at0.z + center.z},
             .triangles = mesh.triangleCount,
             .boxes = turnedBoxes(mesh.boxes, desc.current)});
        return false;
    }
    StaticBatch& batch = staticBatches.batches[at->second.batch];
    const StaticBatch::Member& member = batch.members[at->second.member];
    if (member.placement != desc.current) {
        staticBatches.restless.insert(key);
        return false;
    }
    std::uint32_t& found = batch.found[at->second.member];
    if (member.mesh != desc.mesh || member.opaque != opaque || found != kNoIndex) {
        return false;
    }
    found = index;
    ++batch.foundCount;
    return true;
}

void Renderer::Impl::updateBatches() {
    StaticBatches& all = staticBatches;
    std::uint64_t batched = 0;
    for (std::uint32_t i = 0; i < all.batches.size(); ++i) {
        if (all.batches[i].foundCount != all.batches[i].members.size()) {
            leaveAlone(all, all.batches[i]);
            dropBatch(i);
        }
        batched += all.batches[i].triangles;
    }

    // Batch what is left once it stays the same for a while.
    std::uint64_t hash = 0;
    std::unordered_map<std::uint32_t, std::uint64_t> copies;
    for (const Loose& l : all.loose) {
        copies[l.member.mesh.index()] += l.triangles;
        hash += l.key * 0x9E3779B97F4A7C15ULL;
    }
    all.settled = hash == all.looseHash ? std::min(all.settled + 1, kSettleFrames + 1) : 0;
    all.looseHash = hash;
    if (all.settled == kSettleFrames) {
        std::erase_if(all.loose, [&](const Loose& l) {
            const std::uint64_t whole = copies[l.member.mesh.index()];
            return l.triangles == 0 || (whole > l.triangles && whole > kMaxCopies);
        });
        std::uint64_t triangles = 0;
        for (const Loose& l : all.loose) {
            triangles += l.triangles;
        }
        if (all.loose.size() > 1 && triangles * kNewcomerShare >= batched) {
            split(all, all.loose);
        }
    }
    // One build a frame.
    const auto next = std::ranges::find_if(all.batches, [](const StaticBatch& b) {
        return !b.members.empty() && b.foundCount == b.members.size() &&
               b.level.state == BlasState::Absent && !b.failed;
    });
    if (next != all.batches.end()) {
        buildBatch(static_cast<std::uint32_t>(next - all.batches.begin()));
    }
    for (const StaticBatch& batch : all.batches) {
        if (batch.level.state == BlasState::Absent) {
            leaveAlone(all, batch);
        }
    }
}

void Renderer::Impl::buildBatch(std::uint32_t index) {
    StaticBatch& batch = staticBatches.batches[index];
    batch.failed = true; // Until everything below is there.
    const std::uint64_t bytes = batch.members.size() * sizeof(gpu::Float3x4);
    const auto transforms =
        device->createBuffer({.size = bytes,
                              .usage = rhi::BufferUsage::AccelerationStructureInput,
                              .location = rhi::MemoryLocation::Upload,
                              .category = rhi::MemoryCategory::Staging,
                              .debugName = "batch_transforms"});
    if (!transforms) {
        return;
    }
    batch.transforms = *transforms;
    const std::span<std::byte> out = device->mappedBytes(batch.transforms);
    batch.geometries.clear();
    for (std::size_t i = 0; i < batch.members.size(); ++i) {
        const StaticBatch::Member& member = batch.members[i];
        const Quat unturn = conjugate(batch.turn);
        const Vec3 at = rotate(unturn, toCameraRelative(member.placement.position, batch.origin));
        const gpu::Float3x4 transform =
            objectToWorld({.position = {at.x, at.y, at.z},
                           .rotation = unturn * member.placement.rotation,
                           .scale = member.placement.scale},
                          {});
        std::memcpy(out.subspan(i * sizeof(transform)).data(), &transform, sizeof(transform));
        rhi::BlasTriangles geometry = meshes.get(member.mesh)->blas.front().triangles;
        geometry.opaque = member.opaque;
        geometry.transformBuffer = batch.transforms;
        geometry.transformOffset = i * sizeof(transform);
        batch.geometries.push_back(geometry);
    }
    const rhi::BlasDesc desc{.geometries = batch.geometries,
                             .flags = rhi::AccelerationStructureFlags::PreferFastTrace |
                                      rhi::AccelerationStructureFlags::AllowCompaction,
                             .debugName = "static_batch"};
    const auto sizes = device->blasSizes(desc);
    if (!sizes || !replacementFits(*device, rhi::MemoryCategory::AccelerationStructures,
                                   sizes->storage + sizes->buildScratch)) {
        return;
    }
    const auto blas = device->createBlas(desc);
    if (!blas) {
        return;
    }
    batch.level.handle = *blas;
    batch.level.bytes = sizes->storage;
    batch.level.buildBytes = sizes->storage;
    batch.level.state = BlasState::Pending;
    blasScratch.need = std::max(blasScratch.need, sizes->buildScratch);
    pendingBlas.push_back(BlasRef{.batch = index});
    batch.failed = false;
}

void Renderer::Impl::dropBatch(std::uint32_t index) {
    StaticBatch& batch = staticBatches.batches[index];
    const BlasRef ref{.batch = index};
    std::erase(pendingBlas, ref);
    std::erase(compactQueue, ref);
    std::erase_if(compactions, [&](const Compaction& c) {
        if (c.blas != ref) {
            return false;
        }
        device->destroyAccelerationStructure(c.source);
        return true;
    });
    if (batch.level.state != BlasState::Absent) {
        device->destroyAccelerationStructure(batch.level.handle);
    }
    device->destroyBuffer(batch.transforms);
    std::erase_if(staticBatches.members,
                  [index](const auto& entry) { return entry.second.batch == index; });
    batch = {};
}

void Renderer::Impl::dropBatchesOf(MeshId mesh) {
    for (std::uint32_t i = 0; i < staticBatches.batches.size(); ++i) {
        if (std::ranges::contains(staticBatches.batches[i].members, mesh,
                                  &StaticBatch::Member::mesh)) {
            dropBatch(i);
        }
    }
}

} // namespace kagami::renderer

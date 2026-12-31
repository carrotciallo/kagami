// SPDX-License-Identifier: Apache-2.0
// Skinned instances (docs/animation.md §4). `skin` poses the vertices of every instance on the
// async compute queue, and `refit_blas` refits or rebuilds a BLAS per instance from them before the
// TLAS build. Every skinned instance has a MeshRecord of its own, so the shaders read posed
// vertices like any others.

#include "renderer_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::renderer {
namespace {

constexpr auto kAllShaders = rg::ShaderStages::Task | rg::ShaderStages::Mesh |
                             rg::ShaderStages::Fragment | rg::ShaderStages::Compute;
/// A refit keeps the tree of the pose it was built in, and rays slow down as the pose moves away:
/// a structure is rebuilt after this many refits *(calibrate)*.
constexpr std::uint32_t kMaxRefits = 32;
/// numthreads of skin.slang.
constexpr std::uint32_t kSkinGroup = 64;
/// VkPhysicalDeviceLimits::maxComputeWorkGroupCount guarantees this many groups.
constexpr std::size_t kMaxSkinnedVertices = std::size_t{65535} * kSkinGroup;
constexpr std::uint32_t kInfluences = 4;

[[nodiscard]] Vec3 minOf(const Vec3& a, const Vec3& b) {
    return {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)};
}
[[nodiscard]] Vec3 maxOf(const Vec3& a, const Vec3& b) {
    return {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)};
}

using JointBox = SkinResource::JointBox;
constexpr float kInf = std::numeric_limits<float>::infinity();
constexpr JointBox kEmptyBox{.lo = {kInf, kInf, kInf}, .hi = {-kInf, -kInf, -kInf}};

/// One box per joint up to the last that moves a vertex.
[[nodiscard]] std::vector<JointBox> jointBoxes(const MeshData& data) {
    std::vector<JointBox> boxes;
    for (std::size_t v = 0; v < data.vertices.size(); ++v) {
        const gpu::Float3& p = data.vertices[v].position;
        const gpu::SkinInfluence& influence = data.influences[v];
        const std::array joints{influence.joints.x, influence.joints.y};
        const std::array weights{influence.weights.x, influence.weights.y};
        for (std::uint32_t i = 0; i < kInfluences; ++i) {
            const std::uint32_t shift = 16U * (i % 2U);
            if (((weights.at(i / 2U) >> shift) & 0xFFFFU) == 0) {
                continue;
            }
            const std::uint32_t joint = (joints.at(i / 2U) >> shift) & 0xFFFFU;
            if (joint >= boxes.size()) {
                boxes.resize(std::size_t{joint} + 1, kEmptyBox);
            }
            JointBox& box = boxes[joint];
            box.lo = minOf(box.lo, {p.x, p.y, p.z});
            box.hi = maxOf(box.hi, {p.x, p.y, p.z});
        }
    }
    return boxes;
}

/// Grows `total` by `box` transformed by `m`.
void addTransformed(const JointBox& box, const gpu::Float3x4& m, JointBox& total) {
    const Vec3 center = (box.lo + box.hi) * 0.5F;
    const Vec3 half = (box.hi - box.lo) * 0.5F;
    const auto at = [&](const gpu::Float4& r) {
        return (r.x * center.x) + (r.y * center.y) + (r.z * center.z) + r.w;
    };
    const auto reach = [&](const gpu::Float4& r) {
        return (std::abs(r.x) * half.x) + (std::abs(r.y) * half.y) + (std::abs(r.z) * half.z);
    };
    const Vec3 c{at(m.rows[0]), at(m.rows[1]), at(m.rows[2])};
    const Vec3 e{reach(m.rows[0]), reach(m.rows[1]), reach(m.rows[2])};
    total.lo = minOf(total.lo, c - e);
    total.hi = maxOf(total.hi, c + e);
}

/// A box around the posed mesh: a skinned vertex is a convex combination of its joints' transforms
/// of it, so it lies in the box around the transformed joint boxes.
[[nodiscard]] JointBox posedBox(const SkinResource& skin, std::span<const gpu::Float3x4> palette) {
    JointBox total = kEmptyBox;
    for (std::size_t j = 0; j < skin.joints.size(); ++j) {
        if (skin.joints[j].lo.x <= skin.joints[j].hi.x) {
            addTransformed(skin.joints[j], palette[j], total);
        }
    }
    return total;
}

[[nodiscard]] rhi::BlasTriangles posedTriangles(const SkinResource& skin,
                                                std::uint32_t triangleCount,
                                                rhi::BufferHandle positions,
                                                std::uint32_t firstVertex) {
    return {.vertexBuffer = positions,
            .vertexOffset = std::uint64_t{firstVertex} * sizeof(gpu::Float3),
            .vertexCount = skin.vertexCount,
            .vertexStride = sizeof(gpu::Float3),
            .indexBuffer = skin.buffer,
            .indexOffset = skin.indicesAt,
            .triangleCount = triangleCount};
}

/// Whether the palettes differ in what they hold: the pose moves.
[[nodiscard]] bool differs(const PoseDesc& pose) {
    return pose.current.data() != pose.previous.data() &&
           std::memcmp(pose.current.data(), pose.previous.data(), pose.current.size_bytes()) != 0;
}

/// The scratch a structure needs this frame, aligned for the next one.
[[nodiscard]] std::uint64_t scratchBytes(const rhi::Device& device, const PosedInstance& p,
                                         rhi::AccelerationStructureHandle blas) {
    const rhi::AccelerationStructureSizes sizes = device.accelerationStructureSizes(blas);
    return alignUp(p.rebuild ? sizes.buildScratch : sizes.updateScratch,
                   device.accelerationStructureScratchAlignment());
}

} // namespace

Result<PendingBuffer> Renderer::Impl::addSkin(const MeshData& data, MeshResource& mesh) {
    if (data.influences.size() != data.vertices.size() ||
        data.vertices.size() > kMaxSkinnedVertices || data.finePage || !data.blasLods.empty() ||
        (!data.levelBegin.empty() && data.levelBegin[1] != data.meshlets.size())) {
        return makeError(
            ErrorCode::InvalidArgument,
            "a skinned mesh needs an influence per vertex, and no LODs or fine page: " + mesh.name);
    }
    SkinResource skin{.vertexCount = static_cast<std::uint32_t>(data.vertices.size()),
                      .joints = jointBoxes(data)};
    skin.influencesAt = data.vertices.size_bytes();
    skin.indicesAt = skin.influencesAt + data.influences.size_bytes();
    const std::uint64_t size = skin.indicesAt + data.indices.size_bytes();
    const auto buffer = device->createBuffer(
        rhi::BufferDesc{.size = size,
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst |
                                 rhi::BufferUsage::AccelerationStructureInput,
                        .category = rhi::MemoryCategory::Geometry,
                        .debugName = mesh.name});
    if (!buffer) {
        return std::unexpected(buffer.error());
    }
    skin.buffer = *buffer;
    const auto staging = createStaging(size, "skin_staging");
    if (!staging) {
        device->destroyBuffer(skin.buffer);
        return std::unexpected(staging.error());
    }
    const std::span<std::byte> mapped = device->mappedBytes(*staging);
    std::ranges::copy(std::as_bytes(data.vertices), mapped.begin());
    std::ranges::copy(std::as_bytes(data.influences), mapped.subspan(skin.influencesAt).begin());
    std::ranges::copy(std::as_bytes(data.indices), mapped.subspan(skin.indicesAt).begin());
    mesh.skin = std::move(skin);
    return PendingBuffer{.staging = *staging,
                         .target = *buffer,
                         .regions = {PendingBuffer::Region{.from = *staging, .size = size}},
                         .kind = PendingBuffer::Kind::Skin};
}

SkinResource& Renderer::Impl::skinOf(MeshId id) {
    std::optional<SkinResource>& skin = meshes.get(id)->skin;
    KAGAMI_ASSERT(skin.has_value(), "not a skinned mesh");
    return *skin;
}

void Renderer::Impl::destroySkin(const SkinResource& skin) const {
    device->destroyBuffer(skin.buffer);
    for (const std::vector<PosedBlas>& structures : skin.blas) {
        for (const PosedBlas& blas : structures) {
            device->destroyAccelerationStructure(blas.handle);
        }
    }
}

void Renderer::Impl::beginPoses() {
    for (const PosedInstance& p : posing.instances) {
        if (meshes.get(p.mesh) != nullptr) { // else removed since
            skinOf(p.mesh).posed = 0;
        }
    }
    posing.instances.clear();
    posing.vertexCount = 0;
}

Result<Renderer::Impl::InstanceGeometry>
Renderer::Impl::poseInstance(const FrameDesc& frame, const InstanceDesc& desc, MeshResource& mesh,
                             std::uint32_t slotIndex, bool solid) {
    if (!mesh.skin) {
        if (desc.pose != kNoPose) {
            return makeError(ErrorCode::InvalidArgument, "a pose for a rigid mesh: " + mesh.name);
        }
        return InstanceGeometry{.mesh = desc.mesh.index(), .boundsCenter = mesh.boundsCenter};
    }
    SkinResource& skin = *mesh.skin;
    if (desc.pose >= frame.poses.size()) {
        return makeError(ErrorCode::InvalidArgument,
                         "an instance of a skinned mesh needs a pose: " + mesh.name);
    }
    const PoseDesc& pose = frame.poses[desc.pose];
    if (pose.current.size() < skin.joints.size() || pose.previous.size() != pose.current.size()) {
        return makeError(ErrorCode::InvalidArgument,
                         "a pose with fewer joints than its mesh: " + mesh.name);
    }
    rhi::AccelerationStructureHandle blasHandle;
    bool rebuild = false;
    if (!solid) {
        std::vector<PosedBlas>& structures = skin.blas.at(slotIndex);
        if (skin.posed == structures.size()) {
            const rhi::BlasTriangles triangles =
                posedTriangles(skin, mesh.triangleCount, skin.buffer, 0);
            auto blas = device->createBlas(
                rhi::BlasDesc{.geometries = std::span(&triangles, 1),
                              .flags = rhi::AccelerationStructureFlags::PreferFastTrace |
                                       rhi::AccelerationStructureFlags::AllowUpdate,
                              .debugName = mesh.name});
            if (!blas) {
                return std::unexpected(blas.error());
            }
            // Structures created together would also be rebuilt together: spread them out.
            structures.push_back(PosedBlas{
                .handle = *blas,
                .refits = static_cast<std::uint32_t>(posing.instances.size()) % kMaxRefits});
        }
        const PosedBlas& blas = structures[skin.posed];
        blasHandle = blas.handle;
        rebuild = !blas.built || blas.refits >= kMaxRefits;
    }
    const JointBox box = posedBox(skin, pose.current);
    const Vec3 center = (box.lo + box.hi) * 0.5F;
    gpu::MeshRecord record = mesh.record;
    record.boundsCenter = {center.x, center.y, center.z};
    record.boundsRadius = length(box.hi - center);
    record.headUp = {pose.headUp.x, pose.headUp.y, pose.headUp.z};
    record.headForward = {pose.headForward.x, pose.headForward.y, pose.headForward.z};
    const auto index = static_cast<std::uint32_t>(scratchMeshes.size());
    scratchMeshes.push_back(record);
    posing.instances.push_back(PosedInstance{.mesh = desc.mesh,
                                             .blas = skin.posed,
                                             .pose = desc.pose,
                                             .record = index,
                                             .firstVertex = posing.vertexCount,
                                             .rebuild = rebuild});
    ++skin.posed;
    posing.vertexCount += skin.vertexCount;
    return InstanceGeometry{
        .mesh = index, .boundsCenter = center, .posedBlas = blasHandle, .moving = differs(pose)};
}

Result<void> Renderer::Impl::preparePoses(const FrameDesc& frame, std::uint32_t slotIndex) {
    for (const MeshId id : meshOrder) {
        MeshResource& mesh = *meshes.get(id);
        if (!mesh.skin) {
            continue;
        }
        std::vector<PosedBlas>& structures = mesh.skin->blas.at(slotIndex);
        while (structures.size() > mesh.skin->posed) {
            device->destroyAccelerationStructure(structures.back().handle);
            structures.pop_back();
        }
    }
    if (posing.instances.empty()) {
        return {};
    }
    PosedVertices& posed = slots.at(slotIndex).posed;
    std::vector<std::uint64_t>& offsets = posing.paletteOffsets;
    offsets.clear();
    std::uint64_t paletteBytes = 0;
    for (const PoseDesc& pose : frame.poses) {
        offsets.push_back(paletteBytes);
        paletteBytes += pose.current.size_bytes() + pose.previous.size_bytes();
    }
    if (auto r = reserveBuffer(posed.palettes, posed.palettesCapacity,
                               rhi::BufferDesc{.size = paletteBytes,
                                               .usage = rhi::BufferUsage::Storage,
                                               .location = rhi::MemoryLocation::Upload,
                                               .category = rhi::MemoryCategory::Staging,
                                               .debugName = "palettes"});
        !r) {
        return r;
    }
    const std::uint64_t previousAt = std::uint64_t{posing.vertexCount} * sizeof(gpu::MeshVertex);
    const std::uint64_t positionBytes = std::uint64_t{posing.vertexCount} * sizeof(gpu::Float3);
    if (auto r = reserveBuffer(posed.vertices, posed.verticesCapacity,
                               rhi::BufferDesc{.size = previousAt + positionBytes,
                                               .usage = rhi::BufferUsage::Storage,
                                               .category = rhi::MemoryCategory::Geometry,
                                               .debugName = "posed_vertices",
                                               .concurrent = true});
        !r) {
        return r;
    }
    if (auto r =
            reserveBuffer(posed.positions, posed.positionsCapacity,
                          rhi::BufferDesc{.size = positionBytes,
                                          .usage = rhi::BufferUsage::Storage |
                                                   rhi::BufferUsage::AccelerationStructureInput,
                                          .category = rhi::MemoryCategory::Geometry,
                                          .debugName = "posed_positions"});
        !r) {
        return r;
    }
    const std::span<std::byte> mapped = device->mappedBytes(posed.palettes);
    for (std::size_t i = 0; i < frame.poses.size(); ++i) {
        const PoseDesc& pose = frame.poses[i];
        const auto out =
            std::ranges::copy(std::as_bytes(pose.current), mapped.subspan(offsets[i]).begin()).out;
        std::ranges::copy(std::as_bytes(pose.previous), out);
    }
    const gpu::DeviceAddress palettes = device->bufferAddress(posed.palettes);
    const gpu::DeviceAddress vertices = device->bufferAddress(posed.vertices);
    for (PosedInstance& p : posing.instances) {
        p.palette = palettes + offsets[p.pose];
        p.previousPalette = p.palette + frame.poses[p.pose].current.size_bytes();
        gpu::MeshRecord& record = scratchMeshes[p.record];
        record.vertices = vertices + (std::uint64_t{p.firstVertex} * sizeof(gpu::MeshVertex));
        record.prevPositions =
            vertices + previousAt + (std::uint64_t{p.firstVertex} * sizeof(gpu::Float3));
    }
    return {};
}

Result<void> Renderer::Impl::declareSkinning(const FrameSlot& slot, std::uint32_t slotIndex,
                                             bool refitBlas) {
    std::vector<rg::BufferId>& sources = posing.sources;
    sources.clear();
    for (const MeshId id : meshOrder) {
        MeshResource& mesh = *meshes.get(id);
        if (!mesh.skin || (mesh.skin->posed == 0 && !mesh.skin->uploadPending)) {
            continue;
        }
        SkinResource& skin = *mesh.skin;
        if (!skin.uploadPending) { // else declareUploads() copied it
            skin.graphId = graph.importBuffer(
                skin.buffer, rg::ImportDesc{.state = kSkinSource, .name = "skin_source"});
        }
        graph.exportBuffer(skin.graphId, kSkinSource);
        if (skin.posed != 0) {
            sources.push_back(skin.graphId);
        }
    }
    if (posing.instances.empty()) {
        return {};
    }
    ids.palettes = graph.importBuffer(slot.posed.palettes, rg::ImportDesc{.name = "palettes"});
    ids.posedVertices =
        graph.importBuffer(slot.posed.vertices, rg::ImportDesc{.name = "posed_vertices"});
    ids.posedPositions =
        graph.importBuffer(slot.posed.positions, rg::ImportDesc{.name = "posed_positions"});
    {
        auto pass = graph.addPass("skin", rhi::QueueType::AsyncCompute,
                                  [this](rg::PassContext& c) { recordSkin(c); });
        pass.read(ids.palettes, rg::Access::StorageRead, rg::ShaderStages::Compute);
        for (const rg::BufferId source : sources) {
            pass.read(source, rg::Access::StorageRead, rg::ShaderStages::Compute);
        }
        ids.posedVertices =
            pass.write(ids.posedVertices, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        ids.posedPositions =
            pass.write(ids.posedPositions, rg::Access::StorageWrite, rg::ShaderStages::Compute);
    }
    {
        // Hands the vertices to the graphics passes, which read them through the mesh records.
        // Declared before the refits, so that the graphics queue does not wait for those.
        auto pass =
            graph.addPass("publish_skins", rhi::QueueType::Graphics, [](rg::PassContext&) {});
        pass.sideEffect();
        pass.read(ids.posedVertices, rg::Access::StorageRead, kAllShaders);
    }
    if (!refitBlas) {
        return {};
    }
    frameBuiltAccelerationStructures = true;
    return declareRefits(slotIndex);
}

void Renderer::Impl::recordSkin(rg::PassContext& c) {
    const gpu::DeviceAddress positions = device->bufferAddress(c.buffer(ids.posedPositions));
    c.commands().bindPipeline(pipelines.skin);
    for (const PosedInstance& p : posing.instances) {
        const SkinResource& skin = skinOf(p.mesh);
        const gpu::DeviceAddress source = device->bufferAddress(skin.buffer);
        const gpu::MeshRecord& record = scratchMeshes[p.record];
        c.commands().pushConstants(gpu::SkinParams{
            .vertices = source,
            .influences = source + skin.influencesAt,
            .palette = p.palette,
            .previousPalette = p.previousPalette,
            .posed = record.vertices,
            .previousPositions = record.prevPositions,
            .positions = positions + (std::uint64_t{p.firstVertex} * sizeof(gpu::Float3)),
            .vertexCount = skin.vertexCount});
        c.commands().dispatch((skin.vertexCount + kSkinGroup - 1) / kSkinGroup, 1, 1);
    }
}

Result<void> Renderer::Impl::declareRefits(std::uint32_t slotIndex) {
    posing.scratch.need = 0;
    for (PosedInstance& p : posing.instances) {
        const PosedBlas& blas = skinOf(p.mesh).blas.at(slotIndex)[p.blas];
        // The slot's last frame, whose rays read it, has finished.
        p.graphId = graph.importAccelerationStructure(
            blas.handle,
            rg::ImportDesc{
                .state =
                    blas.built
                        ? rg::ResourceState{.access = rg::Access::AccelerationStructureBuildRead,
                                            .queue = rhi::QueueType::AsyncCompute}
                        : rg::ResourceState{},
                .name = "posed_blas"});
        posing.scratch.need = std::max(posing.scratch.need, scratchBytes(*device, p, blas.handle));
    }
    const auto scratch =
        importScratch(posing.scratch, rhi::QueueType::AsyncCompute, "posed_blas_scratch");
    if (!scratch) {
        return std::unexpected(scratch.error());
    }
    ids.posedScratch = *scratch;
    // Batches that fit the scratch buffer reuse it one after another.
    for (std::size_t begin = 0; begin < posing.instances.size();) {
        std::size_t end = begin;
        std::uint64_t bytes = 0;
        while (end < posing.instances.size()) {
            const PosedInstance& p = posing.instances[end];
            bytes += scratchBytes(*device, p, skinOf(p.mesh).blas.at(slotIndex)[p.blas].handle);
            if (end != begin && bytes > posing.scratch.bytes) {
                break;
            }
            ++end;
        }
        auto pass = graph.addPass("refit_blas", rhi::QueueType::AsyncCompute,
                                  [this, begin, end, slotIndex](rg::PassContext& c) {
                                      recordRefits(c, begin, end, slotIndex);
                                  });
        pass.read(ids.posedPositions, rg::Access::AccelerationStructureBuildInput);
        for (const rg::BufferId source : posing.sources) {
            pass.read(source, rg::Access::AccelerationStructureBuildInput);
        }
        ids.posedScratch = pass.write(ids.posedScratch, rg::Access::AccelerationStructureScratch);
        for (PosedInstance& p : std::span(posing.instances).subspan(begin, end - begin)) {
            p.graphId = pass.write(p.graphId, rg::Access::AccelerationStructureWrite);
            scratchBlas.push_back(p.graphId);
        }
        begin = end;
    }
    return {};
}

void Renderer::Impl::recordRefits(rg::PassContext& c, std::size_t begin, std::size_t end,
                                  std::uint32_t slotIndex) {
    scratchBlasBuilds.clear();
    scratchBlasBuilds.reserve(end - begin);
    scratchRefitTriangles.clear();
    scratchRefitTriangles.reserve(end - begin);
    const rhi::BufferHandle positions = c.buffer(ids.posedPositions);
    std::uint64_t offset = 0;
    for (const PosedInstance& p : std::span(posing.instances).subspan(begin, end - begin)) {
        const SkinResource& skin = skinOf(p.mesh);
        const rhi::AccelerationStructureHandle blas = skin.blas.at(slotIndex)[p.blas].handle;
        scratchRefitTriangles.push_back(
            posedTriangles(skin, meshes.get(p.mesh)->triangleCount, positions, p.firstVertex));
        scratchBlasBuilds.push_back(
            rhi::BlasBuild{.blas = blas,
                           .geometries = std::span(&scratchRefitTriangles.back(), 1),
                           .mode = p.rebuild ? rhi::BuildMode::Build : rhi::BuildMode::Update,
                           .scratchOffset = offset});
        offset += scratchBytes(*device, p, blas);
    }
    c.commands().buildBlas(scratchBlasBuilds, c.buffer(ids.posedScratch));
}

void Renderer::Impl::commitPoses(std::uint32_t slotIndex) {
    posing.stats = {.dispatches = static_cast<std::uint32_t>(posing.instances.size())};
    for (const PosedInstance& p : posing.instances) {
        PosedBlas& blas = skinOf(p.mesh).blas.at(slotIndex)[p.blas];
        if (!p.rebuild) {
            ++blas.refits;
            ++posing.stats.refits;
            continue;
        }
        // The first build keeps the head start that poseInstance() gave the structure.
        blas.refits = blas.built ? 0 : blas.refits;
        blas.built = true;
        ++posing.stats.builds;
    }
    posing.scratch.used = posing.scratch.used || !posing.instances.empty();
}

} // namespace kagami::renderer

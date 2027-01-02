// SPDX-License-Identifier: Apache-2.0
// GPU culling (docs/geometry.md §4.1): instance_cull fills FrameSlot::drawSlots and
// FrameSlot::tasks, from which meshlet_cull makes the meshlet lists that the VisBuffer and
// translucent passes draw indirectly. With occlusion culling both run as phase 1 of §4.2;
// occlusion.cpp declares phase 2.

#include "renderer_impl.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;

} // namespace

void Renderer::Impl::declareInstanceCull(const FrameSlot& slot) {
    ids.drawSlots = graph.importBuffer(slot.drawSlots, rg::ImportDesc{.name = "draw_slots"});
    ids.tasks = graph.importBuffer(slot.tasks, rg::ImportDesc{.name = "tasks"});
    ids.drawnMeshlets = graph.createBuffer(
        rhi::BufferDesc{.size = sizeof(std::uint32_t),
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferSrc |
                                 rhi::BufferUsage::TransferDst,
                        .category = rhi::MemoryCategory::TransientTargets,
                        .debugName = "drawn_meshlets"});
    // As large as the grow-only buffers they go with, so that the graph keeps its allocations.
    ids.meshSlots = graph.createBuffer(rhi::BufferDesc{.size = slot.drawSlotsCapacity,
                                                       .usage = rhi::BufferUsage::Storage |
                                                                rhi::BufferUsage::Indirect |
                                                                rhi::BufferUsage::TransferDst,
                                                       .category = rhi::MemoryCategory::Geometry,
                                                       .debugName = "mesh_slots"});
    meshletLists = slot.drawSlotsCapacity / sizeof(gpu::DrawSlot) * sizeof(std::uint32_t);
    ids.meshlets = graph.createBuffer(rhi::BufferDesc{
        .size = meshletLists + (std::uint64_t{meshletEntries} * sizeof(std::uint32_t)),
        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst,
        .category = rhi::MemoryCategory::Geometry,
        .debugName = "meshlets"});
    // Every slot starts at zero groups (scene.cpp writes the template into the scene buffer);
    // phase 2 starts its copy of the VisBuffer slots from the same template.
    {
        auto pass =
            graph.addPass("cull_reset", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().fillBuffer(c.buffer(ids.drawnMeshlets), 0, sizeof(std::uint32_t), 0);
                if (drawSlotCount == 0) { // a frame without instances: no zero-size copy
                    return;
                }
                c.commands().fillBuffer(c.buffer(ids.meshlets), 0, meshletLists, 0);
                for (const rg::BufferId to : {ids.drawSlots, ids.meshSlots}) {
                    c.commands().copyBuffer(c.buffer(ids.scene), scene.drawSlots, c.buffer(to), 0,
                                            std::uint64_t{drawSlotCount} * sizeof(gpu::DrawSlot));
                    if (occlusion.active) {
                        c.commands().copyBuffer(c.buffer(ids.scene), scene.drawSlots, c.buffer(to),
                                                std::uint64_t{drawSlotCount} *
                                                    sizeof(gpu::DrawSlot),
                                                visDraws.size() * sizeof(gpu::DrawSlot));
                    }
                }
            });
        pass.read(ids.scene, rg::Access::TransferSrc);
        ids.drawSlots = pass.write(ids.drawSlots, rg::Access::TransferDst);
        ids.meshSlots = pass.write(ids.meshSlots, rg::Access::TransferDst);
        ids.meshlets = pass.write(ids.meshlets, rg::Access::TransferDst);
        ids.drawnMeshlets = pass.write(ids.drawnMeshlets, rg::Access::TransferDst);
    }
    if (occlusion.active) {
        declareVisibility();
    }
    auto pass =
        graph.addPass("instance_cull", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            if (cullItemCount == 0) {
                return;
            }
            c.commands().bindPipeline(pipelines.instanceCull);
            c.commands().pushConstants(gpu::InstanceCullParams{
                .frame = geometryAddress(),
                .items = frameAddress + scene.cullItems,
                .slots = device->bufferAddress(c.buffer(ids.drawSlots)),
                .itemCount = cullItemCount,
                .slotOffset = 0,
                .taskOffset = 0,
                .lodScale = lodScale,
                .occlusion =
                    occlusionParams(c, occlusion.active ? gpu::kCullPhase1 : gpu::kCullFrustum)});
            c.commands().dispatch((cullItemCount + 63) / 64, 1, 1);
        });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    if (occlusion.active) {
        pass.read(ids.visibilityWords, rg::Access::StorageRead, kCompute);
    }
    ids.drawSlots = pass.write(ids.drawSlots, rg::Access::StorageWrite, kCompute);
    ids.tasks = pass.write(ids.tasks, rg::Access::StorageWrite, kCompute);
    declareMeshletCull("meshlet_cull", occlusion.active ? gpu::kCullPhase1 : gpu::kCullFrustum);
}

MeshletList Renderer::Impl::visList(const VisDraw& draw, bool late) const {
    return {.slot = draw.list.slot + (late ? drawSlotCount : 0),
            .first = draw.list.first + (late ? visMeshlets : 0),
            .capacity = draw.list.capacity};
}

gpu::VisBufferParams Renderer::Impl::meshDraw(rg::PassContext& c, const MeshletList& list,
                                              std::uint64_t frame) const {
    const auto lengths = device->bufferAddress(c.buffer(ids.meshlets));
    return {.frame = frame,
            .meshlets =
                lengths + meshletLists + (std::uint64_t{list.first} * sizeof(std::uint32_t)),
            .length = lengths + (std::uint64_t{list.slot} * sizeof(std::uint32_t))};
}

void Renderer::Impl::cullSlot(rg::PassContext& c, std::uint32_t slot, std::uint32_t taskBase,
                              const MeshletList& list, std::uint32_t phase,
                              bool translucent) const {
    const gpu::VisBufferParams draw = meshDraw(c, list, geometryAddress());
    const auto counter = device->bufferAddress(c.buffer(ids.drawnMeshlets));
    c.commands().pushConstants(gpu::MeshletCullParams{
        .frame = draw.frame,
        .meshlets = draw.meshlets,
        .length = draw.length,
        .slot = device->bufferAddress(c.buffer(ids.meshSlots)) +
                (std::uint64_t{list.slot} * sizeof(gpu::DrawSlot)),
        .drawnMeshlets = translucent ? 0 : counter,
        .taskBase = taskBase,
        .ordered = translucent ? 1U : 0U,
        .lodScale = translucent ? 0.0F : lodScale,
        .capacity = list.capacity,
        .occlusion = occlusionParams(c, translucent ? gpu::kCullFrustum : phase)});
    c.commands().dispatchIndirect(c.buffer(ids.drawSlots),
                                  std::uint64_t{slot} * sizeof(gpu::DrawSlot));
}

void Renderer::Impl::declareMeshletCull(std::string_view name, std::uint32_t phase) {
    auto pass = graph.addPass(name, rhi::QueueType::Graphics, [this, phase](rg::PassContext& c) {
        const bool late = phase == gpu::kCullPhase2;
        c.commands().bindPipeline(pipelines.meshletCull);
        // Phase 2 has its own copy of the slots and task items.
        for (std::uint32_t i = 0; i < visDraws.size(); ++i) {
            cullSlot(c, (late ? drawSlotCount : 0) + i,
                     (late ? taskCapacity : 0) + visDraws[i].taskBase, visList(visDraws[i], late),
                     phase, false);
        }
        if (!late) {
            for (const TranslucentDraw& draw : translucentDraws) {
                cullSlot(c, draw.list.slot, draw.taskBase, draw.list, phase, true);
            }
        }
    });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.drawSlots, rg::Access::IndirectRead);
    pass.read(ids.tasks, rg::Access::StorageRead, kCompute);
    if (phase == gpu::kCullPhase1) {
        pass.read(ids.visibilityWords, rg::Access::StorageRead, kCompute);
    } else if (phase == gpu::kCullPhase2) {
        pass.read(ids.hiz, rg::Access::StorageRead, kCompute);
        ids.visibilityWords = pass.write(ids.visibilityWords, rg::Access::StorageWrite, kCompute);
    }
    ids.drawnMeshlets = pass.write(ids.drawnMeshlets, rg::Access::StorageWrite, kCompute);
    ids.meshSlots = pass.write(ids.meshSlots, rg::Access::StorageWrite, kCompute);
    ids.meshlets = pass.write(ids.meshlets, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::readCull(rg::PassBuilder& pass) const {
    pass.read(ids.meshSlots, rg::Access::IndirectRead);
    pass.read(ids.meshlets, rg::Access::StorageRead, rg::ShaderStages::Mesh);
    pass.read(ids.tasks, rg::Access::StorageRead, rg::ShaderStages::Mesh);
}

void Renderer::Impl::drawMeshlets(rg::PassContext& c, const MeshletList& list,
                                  std::uint64_t frame) const {
    const rhi::BufferHandle args = c.buffer(ids.meshSlots);
    const std::uint64_t at = std::uint64_t{list.slot} * sizeof(gpu::DrawSlot);
    c.commands().pushConstants(meshDraw(c, list, frame));
    c.commands().drawMeshTasksIndirectCount(args, at, args, at + offsetof(gpu::DrawSlot, drawCount),
                                            1);
}

} // namespace kagami::renderer

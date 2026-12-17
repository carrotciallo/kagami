// SPDX-License-Identifier: Apache-2.0
// GPU instance culling (docs/geometry.md §4.1): instance_cull fills FrameSlot::drawSlots and
// FrameSlot::tasks, which the VisBuffer and translucent passes draw indirectly. With occlusion
// culling it runs as phase 1 of §4.2; occlusion.cpp declares phase 2.

#include "renderer_impl.hpp"

#include <cstddef>
#include <cstdint>

namespace kagami::renderer {

void Renderer::Impl::declareInstanceCull(const FrameSlot& slot) {
    ids.drawSlots = graph.importBuffer(slot.drawSlots, rg::ImportDesc{.name = "draw_slots"});
    ids.tasks = graph.importBuffer(slot.tasks, rg::ImportDesc{.name = "tasks"});
    ids.drawnMeshlets = graph.createBuffer(
        rhi::BufferDesc{.size = sizeof(std::uint32_t),
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferSrc |
                                 rhi::BufferUsage::TransferDst,
                        .category = rhi::MemoryCategory::TransientTargets,
                        .debugName = "drawn_meshlets"});
    // Every slot starts at zero groups (scene.cpp writes the template into the scene buffer);
    // phase 2 starts its copy of the VisBuffer slots from the same template.
    {
        auto pass =
            graph.addPass("cull_reset", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().fillBuffer(c.buffer(ids.drawnMeshlets), 0, sizeof(std::uint32_t), 0);
                if (drawSlotCount == 0) { // a frame without instances: no zero-size copy
                    return;
                }
                const rhi::BufferHandle drawSlots = c.buffer(ids.drawSlots);
                c.commands().copyBuffer(c.buffer(ids.scene), scene.drawSlots, drawSlots, 0,
                                        std::uint64_t{drawSlotCount} * sizeof(gpu::DrawSlot));
                if (occlusion.active) {
                    c.commands().copyBuffer(c.buffer(ids.scene), scene.drawSlots, drawSlots,
                                            std::uint64_t{drawSlotCount} * sizeof(gpu::DrawSlot),
                                            visDraws.size() * sizeof(gpu::DrawSlot));
                }
            });
        pass.read(ids.scene, rg::Access::TransferSrc);
        ids.drawSlots = pass.write(ids.drawSlots, rg::Access::TransferDst);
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
                .frame = frameAddress,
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
    constexpr auto kCompute = rg::ShaderStages::Compute;
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    if (occlusion.active) {
        pass.read(ids.visibilityWords, rg::Access::StorageRead, kCompute);
    }
    ids.drawSlots = pass.write(ids.drawSlots, rg::Access::StorageWrite, kCompute);
    ids.tasks = pass.write(ids.tasks, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::readCull(rg::PassBuilder& pass) const {
    pass.read(ids.drawSlots, rg::Access::IndirectRead);
    pass.read(ids.tasks, rg::Access::StorageRead, rg::ShaderStages::Task);
}

void Renderer::Impl::drawCullSlot(rg::PassContext& c, std::uint32_t slot) const {
    const rhi::BufferHandle args = c.buffer(ids.drawSlots);
    const std::uint64_t at = std::uint64_t{slot} * sizeof(gpu::DrawSlot);
    c.commands().drawMeshTasksIndirectCount(args, at, args, at + offsetof(gpu::DrawSlot, drawCount),
                                            1);
}

} // namespace kagami::renderer

// SPDX-License-Identifier: Apache-2.0
// GPU instance culling (docs/geometry.md §4.1): instance_cull fills FrameSlot::drawSlots and
// FrameSlot::tasks, which the VisBuffer and translucent passes draw indirectly.

#include "renderer_impl.hpp"

#include <cstddef>
#include <cstdint>

namespace kagami::renderer {

void Renderer::Impl::declareInstanceCull(const FrameSlot& slot) {
    ids.drawSlots = graph.importBuffer(slot.drawSlots, rg::ImportDesc{.name = "draw_slots"});
    ids.tasks = graph.importBuffer(slot.tasks, rg::ImportDesc{.name = "tasks"});
    // Every slot starts at zero groups (scene.cpp writes the template into the scene buffer).
    {
        auto pass =
            graph.addPass("cull_reset", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                if (drawSlotCount == 0) { // a frame without instances: no zero-size copy
                    return;
                }
                c.commands().copyBuffer(c.buffer(ids.scene), scene.drawSlots,
                                        c.buffer(ids.drawSlots), 0,
                                        std::uint64_t{drawSlotCount} * sizeof(gpu::DrawSlot));
            });
        pass.read(ids.scene, rg::Access::TransferSrc);
        ids.drawSlots = pass.write(ids.drawSlots, rg::Access::TransferDst);
    }
    auto pass =
        graph.addPass("instance_cull", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            if (cullItemCount == 0) {
                return;
            }
            c.commands().bindPipeline(pipelines.instanceCull);
            c.commands().pushConstants(
                gpu::InstanceCullParams{.frame = frameAddress,
                                        .items = frameAddress + scene.cullItems,
                                        .slots = device->bufferAddress(c.buffer(ids.drawSlots)),
                                        .itemCount = cullItemCount});
            c.commands().dispatch((cullItemCount + 63) / 64, 1, 1);
        });
    constexpr auto kCompute = rg::ShaderStages::Compute;
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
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

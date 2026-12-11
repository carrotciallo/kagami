// SPDX-License-Identifier: Apache-2.0
// Forward translucency (docs/rendering.md §9.1): blended and transmissive instances drawn back to
// front over the resolved opaque radiance, then composited into it before TAAU.

#include "renderer_impl.hpp"

#include <array>

namespace kagami::renderer {
namespace {

constexpr auto kFragment = rg::ShaderStages::Fragment;
constexpr auto kCompute = rg::ShaderStages::Compute;

} // namespace

void Renderer::Impl::declareTranslucent() {
    if (translucentDraws.empty()) {
        return;
    }
    using U = rhi::TextureUsage;
    rg::TextureId translucent =
        createTarget(rhi::Format::Rgba16Float, U::ColorAttachment | U::Storage, "translucent");
    {
        auto pass = graph.addPass(
            "translucent", rhi::QueueType::Graphics, [this, translucent](rg::PassContext& c) {
                const std::array colors{rhi::ColorAttachment{.texture = c.texture(translucent)},
                                        rhi::ColorAttachment{.texture = c.texture(ids.reactive),
                                                             .load = rhi::LoadOp::Load}};
                const rhi::DepthAttachment depthAttachment{
                    .texture = c.texture(ids.depth), .load = rhi::LoadOp::Load, .readOnly = true};
                c.commands().beginRendering(rhi::RenderingDesc{.colors = colors,
                                                               .depth = &depthAttachment,
                                                               .width = frameExtent.width,
                                                               .height = frameExtent.height});
                c.commands().bindPipeline(pipelines.translucent);
                for (const TranslucentDraw& draw : translucentDraws) {
                    c.commands().setCullMode(draw.doubleSided ? rhi::CullMode::None
                                                              : rhi::CullMode::Back);
                    c.commands().pushConstants(
                        gpu::VisBufferParams{.frame = frameAddress, .taskBase = draw.taskBase});
                    c.commands().drawMeshTasks(draw.taskCount, 1, 1);
                }
                c.commands().endRendering();
            });
        constexpr auto kStages =
            rg::ShaderStages::Task | rg::ShaderStages::Mesh | rg::ShaderStages::Fragment;
        pass.read(ids.scene, rg::Access::StorageRead, kStages);
        pass.read(ids.bsdfLuts, rg::Access::StorageRead, kFragment);
        pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kFragment);
        pass.read(ids.radianceCache, rg::Access::StorageRead, kFragment);
        readSky(pass, kFragment);
        pass.read(ids.depth, rg::Access::DepthAttachmentRead);
        translucent = pass.write(translucent, rg::Access::ColorAttachmentWrite);
        ids.reactive = pass.write(ids.reactive, rg::Access::ColorAttachmentWrite);
    }
    auto pass = graph.addPass(
        "translucent_composite", rhi::QueueType::Graphics, [this, translucent](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.translucentComposite);
            c.commands().pushConstants(
                gpu::TranslucentCompositeParams{.frame = frameAddress,
                                                .translucent = storageSlot(c, translucent),
                                                .radiance = storageSlot(c, ids.radiance)});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(translucent, rg::Access::StorageRead, kCompute);
    ids.radiance = pass.write(ids.radiance, rg::Access::StorageWrite, kCompute);
}

} // namespace kagami::renderer

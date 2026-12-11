// SPDX-License-Identifier: Apache-2.0
// Translucency (docs/rendering.md §9.1, §9.2): the nearest refracting surface per pixel through a
// prepass and a compute resolve, blended instances and particles drawn back to front over it, then
// composited into the resolved opaque radiance before TAAU.

#include "renderer_impl.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <ranges>

namespace kagami::renderer {
namespace {

constexpr auto kFragment = rg::ShaderStages::Fragment;
constexpr auto kCompute = rg::ShaderStages::Compute;

} // namespace

Result<void> Renderer::Impl::gatherParticles(const FrameDesc& frame, const Vec3d& origin) {
    scratchParticles.clear();
    particleOrder = 0;
    // The reference has no particles (§9.3); Converge frames would only blend them over it.
    if (frame.accumulation == Accumulation::Converge || frame.particles.empty()) {
        return {};
    }
    scratchParticles.reserve(frame.particles.size());
    Vec3 centroid{0.0F, 0.0F, 0.0F};
    for (const ParticleDesc& particle : frame.particles) {
        const ImageResource* image =
            particle.texture.isValid() ? images.get(particle.texture) : nullptr;
        if (!(particle.size > 0.0F) || (particle.texture.isValid() && image == nullptr)) {
            return makeError(ErrorCode::InvalidArgument,
                             "particles need a positive size and, if textured, a known image");
        }
        const Vec3 p = toCameraRelative(particle.position, origin);
        centroid = {centroid.x + p.x, centroid.y + p.y, centroid.z + p.z};
        const auto& c = particle.color;
        const auto& e = particle.emission;
        scratchParticles.push_back(
            gpu::ParticleRecord{.position = {p.x, p.y, p.z},
                                .size = particle.size,
                                .color = {c[0], c[1], c[2], c[3]},
                                .emission = {e[0], e[1], e[2]},
                                .rotation = particle.rotation,
                                .texture = image != nullptr ? image->sampled : 0U});
    }
    // §9.3: back to front; ties keep submission order. Primitive order is blend order.
    std::ranges::stable_sort(scratchParticles, std::ranges::greater{},
                             [](const gpu::ParticleRecord& r) {
                                 const gpu::Float3 p = r.position;
                                 return (p.x * p.x) + (p.y * p.y) + (p.z * p.z);
                             });
    // One draw for all particles, sorted among the instances by the particles' centroid.
    const float inverse = 1.0F / static_cast<float>(scratchParticles.size());
    const Vec3 m{centroid.x * inverse, centroid.y * inverse, centroid.z * inverse};
    const float centroid2 = (m.x * m.x) + (m.y * m.y) + (m.z * m.z);
    particleOrder = static_cast<std::size_t>(
        std::ranges::count_if(translucentDraws, [centroid2](const TranslucentDraw& d) {
            return d.distance2 > centroid2;
        }));
    return {};
}

// The nearest refracting surface of each pixel (docs/rendering.md §9.2): the prepass writes its
// visibility and joins its depth to the opaque depth, and the resolve shades it into `translucent`,
// clearing the pixels without one.
void Renderer::Impl::declareRefraction(rg::TextureId& translucent) {
    using U = rhi::TextureUsage;
    rg::TextureId visibility = createTarget(rhi::Format::Rg32Uint, U::ColorAttachment | U::Storage,
                                            "translucent_visibility");
    {
        auto pass = graph.addPass(
            "translucent_prepass", rhi::QueueType::Graphics,
            [this, visibility](rg::PassContext& c) {
                const auto invalid = std::bit_cast<float>(gpu::kInvalidInstance);
                const std::array colors{
                    rhi::ColorAttachment{.texture = c.texture(visibility),
                                         .clearColor = {invalid, invalid, 0.0F, 0.0F}}};
                const rhi::DepthAttachment depthAttachment{.texture = c.texture(ids.depth),
                                                           .load = rhi::LoadOp::Load};
                c.commands().beginRendering(rhi::RenderingDesc{.colors = colors,
                                                               .depth = &depthAttachment,
                                                               .width = frameExtent.width,
                                                               .height = frameExtent.height});
                c.commands().bindPipeline(pipelines.translucentPrepass);
                // Front to back: the draws are sorted back to front.
                for (const TranslucentDraw& draw : translucentDraws | std::views::reverse) {
                    if (draw.blend) {
                        continue;
                    }
                    c.commands().setCullMode(draw.doubleSided ? rhi::CullMode::None
                                                              : rhi::CullMode::Back);
                    c.commands().pushConstants(
                        gpu::VisBufferParams{.frame = frameAddress, .taskBase = draw.taskBase});
                    c.commands().drawMeshTasks(draw.taskCount, 1, 1);
                }
                c.commands().endRendering();
            });
        pass.read(ids.scene, rg::Access::StorageRead,
                  rg::ShaderStages::Task | rg::ShaderStages::Mesh | rg::ShaderStages::Fragment);
        visibility = pass.write(visibility, rg::Access::ColorAttachmentWrite);
        ids.depth = pass.write(ids.depth, rg::Access::DepthAttachmentWrite);
    }
    auto pass = graph.addPass("translucent_resolve", rhi::QueueType::Graphics,
                              [this, visibility, translucent](rg::PassContext& c) {
                                  c.commands().bindPipeline(pipelines.translucentResolve);
                                  c.commands().pushConstants(gpu::TranslucentResolveParams{
                                      .frame = frameAddress,
                                      .visibility = storageSlot(c, visibility),
                                      .translucent = storageSlot(c, translucent),
                                      .reactive = storageSlot(c, ids.reactive)});
                                  c.commands().dispatch(groups[0], groups[1], 1);
                              });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.bsdfLuts, rg::Access::StorageRead, kCompute);
    pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
    pass.read(ids.radianceCache, rg::Access::StorageRead, kCompute);
    readSky(pass, kCompute);
    pass.read(visibility, rg::Access::StorageRead, kCompute);
    translucent = pass.write(translucent, rg::Access::StorageWrite, kCompute);
    ids.reactive = pass.write(ids.reactive, rg::Access::StorageWrite, kCompute);
}

// Blended instances and particles, back to front over the refracting layer (or a cleared one),
// tested against the opaque and refracting depth (docs/rendering.md §9.1, §9.3).
void Renderer::Impl::declareBlending(rg::TextureId& translucent, bool refracting) {
    auto pass = graph.addPass(
        "translucent", rhi::QueueType::Graphics,
        [this, translucent, refracting](rg::PassContext& c) {
            const std::array colors{
                rhi::ColorAttachment{.texture = c.texture(translucent),
                                     .load = refracting ? rhi::LoadOp::Load : rhi::LoadOp::Clear},
                rhi::ColorAttachment{.texture = c.texture(ids.reactive),
                                     .load = rhi::LoadOp::Load}};
            const rhi::DepthAttachment depthAttachment{
                .texture = c.texture(ids.depth), .load = rhi::LoadOp::Load, .readOnly = true};
            c.commands().beginRendering(rhi::RenderingDesc{.colors = colors,
                                                           .depth = &depthAttachment,
                                                           .width = frameExtent.width,
                                                           .height = frameExtent.height});
            const auto drawInstances = [&](std::size_t first, std::size_t last) {
                c.commands().bindPipeline(pipelines.translucent);
                for (std::size_t i = first; i < last; ++i) {
                    const TranslucentDraw& draw = translucentDraws[i];
                    if (!draw.blend) {
                        continue;
                    }
                    c.commands().setCullMode(draw.doubleSided ? rhi::CullMode::None
                                                              : rhi::CullMode::Back);
                    c.commands().pushConstants(
                        gpu::VisBufferParams{.frame = frameAddress, .taskBase = draw.taskBase});
                    c.commands().drawMeshTasks(draw.taskCount, 1, 1);
                }
            };
            drawInstances(0, particleOrder);
            if (!scratchParticles.empty()) {
                const auto count = static_cast<std::uint32_t>(scratchParticles.size());
                c.commands().bindPipeline(pipelines.particles);
                c.commands().pushConstants(
                    gpu::ParticleParams{.frame = frameAddress,
                                        .particles = frameAddress + scene.particles,
                                        .count = count,
                                        .gbufferPosition = storageSlot(c, ids.gbuffer[0])});
                c.commands().drawMeshTasks(
                    (count + gpu::kParticlesPerGroup - 1) / gpu::kParticlesPerGroup, 1, 1);
            }
            drawInstances(particleOrder, translucentDraws.size());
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
    if (!scratchParticles.empty()) {
        pass.read(ids.gbuffer[0], rg::Access::StorageRead, kFragment);
    }
    translucent = pass.write(translucent, rg::Access::ColorAttachmentWrite);
    ids.reactive = pass.write(ids.reactive, rg::Access::ColorAttachmentWrite);
}

void Renderer::Impl::declareTranslucent() {
    if (translucentDraws.empty() && scratchParticles.empty()) {
        return;
    }
    using U = rhi::TextureUsage;
    rg::TextureId translucent =
        createTarget(rhi::Format::Rgba16Float, U::ColorAttachment | U::Storage, "translucent");
    const bool refracting =
        std::ranges::any_of(translucentDraws, std::not_fn(&TranslucentDraw::blend));
    const bool blending =
        !scratchParticles.empty() || std::ranges::any_of(translucentDraws, &TranslucentDraw::blend);
    if (refracting) {
        declareRefraction(translucent);
    }
    if (blending) {
        declareBlending(translucent, refracting);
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

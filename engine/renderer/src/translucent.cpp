// SPDX-License-Identifier: Apache-2.0
// Translucency (docs/rendering.md §9.1, §9.2): the nearest refracting surface per pixel through a
// prepass and a compute resolve, over the opaque radiance, then blended instances and particles
// drawn back to front over both.

#include "renderer_impl.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <ranges>
#include <string_view>

namespace kagami::renderer {
namespace {

constexpr auto kFragment = rg::ShaderStages::Fragment;
constexpr auto kCompute = rg::ShaderStages::Compute;
/// Edge of the blocks of which one pixel follows the reflections.
constexpr std::uint32_t kReflectionBlock = 4;

} // namespace

Result<void> Renderer::Impl::gatherParticles(const FrameDesc& frame, const Vec3d& origin) {
    scratchParticles.clear();
    particleOrder = 0;
    // The reference has no particles (§9.3); Converge frames would only blend them over it.
    if (frame.accumulation == Accumulation::Converge || frame.particles.empty()) {
        return {};
    }
    // One particle draw: its mesh group count must stay within one drawMeshTasks() call.
    if (frame.particles.size() > std::size_t{rhi::kMaxMeshTaskGroupsX} * gpu::kParticlesPerGroup) {
        return makeError(ErrorCode::InvalidArgument, "too many particles for one frame");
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
// visibility and motion and joins its depth to the opaque depth.
void Renderer::Impl::declareRefractionPrepass() {
    using U = rhi::TextureUsage;
    auto& r = ids.refraction;
    r.visibility = createTarget(rhi::Format::Rg32Uint, U::ColorAttachment | U::Storage,
                                "translucent_visibility");
    // Its own: resolve writes that of the surfaces behind at the same time, and the guides need
    // both.
    r.motion =
        createTarget(rhi::Format::Rg32Float, U::ColorAttachment | U::Storage, "translucent_motion");
    declareGlassDraws({.visibility = &r.visibility,
                       .depth = &ids.depth,
                       .frame = frameAddress,
                       .extent = frameExtent},
                      r.motion);
}

void Renderer::Impl::declareGlassDraws(const VisTarget& target, rg::TextureId& motion) {
    auto pass = graph.addPass(
        "translucent_prepass", rhi::QueueType::Graphics,
        [this, visibility = *target.visibility, depth = *target.depth, motion, frame = target.frame,
         extent = target.extent](rg::PassContext& c) {
            const auto invalid = std::bit_cast<float>(gpu::kInvalidInstance);
            const std::array colors{
                rhi::ColorAttachment{.texture = c.texture(visibility),
                                     .clearColor = {invalid, invalid, 0.0F, 0.0F}},
                rhi::ColorAttachment{.texture = c.texture(motion)}};
            const rhi::DepthAttachment depthAttachment{.texture = c.texture(depth),
                                                       .load = rhi::LoadOp::Load};
            c.commands().beginRendering(rhi::RenderingDesc{.colors = colors,
                                                           .depth = &depthAttachment,
                                                           .width = extent.width,
                                                           .height = extent.height});
            c.commands().bindPipeline(pipelines.translucentPrepass);
            // Front to back: the draws are sorted back to front.
            for (const TranslucentDraw& draw : translucentDraws | std::views::reverse) {
                if (draw.blend) {
                    continue;
                }
                c.commands().setCullMode(draw.doubleSided ? rhi::CullMode::None
                                                          : rhi::CullMode::Back);
                drawMeshlets(c, draw.list, frame);
            }
            c.commands().endRendering();
        });
    pass.read(ids.scene, rg::Access::StorageRead,
              rg::ShaderStages::Mesh | rg::ShaderStages::Fragment);
    readCull(pass);
    *target.visibility = pass.write(*target.visibility, rg::Access::ColorAttachmentWrite);
    motion = pass.write(motion, rg::Access::ColorAttachmentWrite);
    *target.depth = pass.write(*target.depth, rg::Access::DepthAttachmentWrite);
}

gpu::TranslucentResolveParams Renderer::Impl::refractionParams(rg::PassContext& c) const {
    const auto& t = ids.refraction;
    return {.frame = frameAddress,
            .visibility = storageSlot(c, t.visibility),
            .translucent = storageSlot(c, t.layer),
            .guide = storageSlot(c, t.guide),
            .reflection = storageSlot(c, t.reflection),
            .feedback = textureFeedbackAddress(c),
            .tiles = device->bufferAddress(c.buffer(ids.diTiles)),
            .opaque = storageSlot(c, ids.visibility),
            .through = storageSlot(c, t.through),
            .place = storageSlot(c, t.place),
            .block = kReflectionBlock,
            .mirrored = storageSlot(c, t.mirrored),
            .stride = nativeSurfaces ? 2U : 1U,
            .queue = device->bufferAddress(c.buffer(ids.rayQueues.glass.buffer))};
}

void Renderer::Impl::recordRefractionTrace(rg::PassContext& c, Rays rays) const {
    const gpu::TranslucentResolveParams params = refractionParams(c);
    const auto bind = [&](rhi::PipelineHandle pipeline) {
        c.commands().bindPipeline(pipeline);
        c.commands().pushConstants(params);
    };
    if (rays != Rays::Quick) {
        bind(rays == Rays::Shade ? pipelines.glassShade : pipelines.glassRefraction);
        dispatchQueue(c, ids.rayQueues.glass, rays);
        return;
    }
    if (ultraTransmission) {
        bind(pipelines.translucentUltra);
        c.commands().dispatch(groups[0], groups[1], 2);
        return;
    }
    // First, as its threads take longest: the others keep the GPU busy meanwhile.
    bind(pipelines.glassReflection);
    c.commands().dispatch((groups[0] + kReflectionBlock - 1) / kReflectionBlock,
                          (groups[1] + kReflectionBlock - 1) / kReflectionBlock, 1);
    bind(pipelines.glassQuick); // glass_fill gives the pixels that `stride` leaves out theirs.
    c.commands().dispatch((groups[0] + params.stride - 1) / params.stride, groups[1], 1);
}

// Shades that surface, clearing the pixels without one: its own light and reflections, and where in
// the opaque image of the frame lies what it lets through, which glass_image adds.
void Renderer::Impl::declareRefractionTrace(Rays rays) {
    if (!refracting || (rays != Rays::Quick && ultraTransmission)) { // Ultra queues nothing.
        return;
    }
    auto& r = ids.refraction;
    const auto target = [this](rhi::Format format, std::string_view name) {
        return createTarget(format, rhi::TextureUsage::Storage, name);
    };
    if (rays == Rays::Quick) {
        r.layer = target(rhi::Format::Rgba16Float, "translucent_glass");
        r.guide = target(rhi::Format::Rgba16Float, "translucent_guide");
        r.reflection = target(rhi::Format::Rgba16Float, "translucent_reflection");
        r.through = target(rhi::Format::Rgba16Float, "translucent_through");
        r.mirrored = target(rhi::Format::Rgba16Float, "translucent_mirrored");
        r.place = target(rhi::Format::Rgba32Float, "translucent_place");
    }
    constexpr std::array<std::string_view, 3> kNames{"translucent_quick", "translucent_shade",
                                                     "translucent_resolve"};
    auto pass =
        graph.addPass(kNames[std::to_underlying(rays)], rhi::QueueType::Graphics,
                      [this, rays](rg::PassContext& c) { recordRefractionTrace(c, rays); });
    useQueue(pass, ids.rayQueues.glass, rays);
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.bsdfLuts, rg::Access::StorageRead, kCompute);
    pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
    pass.read(ids.tlasTransmissive, rg::Access::AccelerationStructureRead, kCompute);
    // As the lighting passes declare it: a plain read would hold back the ones that write it.
    ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageShared, kCompute);
    pass.read(ids.diTiles, rg::Access::StorageRead, kCompute);
    readSky(pass, kCompute);
    if (!posing.instances.empty()) {
        pass.read(ids.posedVertices, rg::Access::StorageRead, kCompute);
    }
    pass.read(r.visibility, rg::Access::StorageRead, kCompute);
    pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
    for (rg::TextureId* t :
         {&r.layer, &r.guide, &r.reflection, &r.through, &r.place, &r.mirrored}) {
        *t = pass.write(*t, rg::Access::StorageWrite, kCompute);
    }
    writeTextureFeedback(pass);
}

// Blended instances and particles, back to front, tested against the opaque and refracting depth
// (docs/rendering.md §9.1, §9.3).
rg::TextureId Renderer::Impl::declareBlending() {
    const rg::TextureId translucent = createTarget(
        rhi::Format::Rgba16Float, rhi::TextureUsage::ColorAttachment | rhi::TextureUsage::Storage,
        "translucent");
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
            const auto drawInstances = [&](std::size_t first, std::size_t last) {
                c.commands().bindPipeline(pipelines.translucent);
                for (std::size_t i = first; i < last; ++i) {
                    const TranslucentDraw& draw = translucentDraws[i];
                    if (!draw.blend) {
                        continue;
                    }
                    c.commands().setCullMode(draw.doubleSided ? rhi::CullMode::None
                                                              : rhi::CullMode::Back);
                    drawMeshlets(c, draw.list, frameAddress);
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
    constexpr auto kStages = rg::ShaderStages::Mesh | rg::ShaderStages::Fragment;
    // Instances shade in Fragment; particles shade their cards in Mesh (particleLight: NEE,
    // indirect rays into the TLAS, the cache and the sky; #96 A03).
    constexpr auto kLit = rg::ShaderStages::Mesh | rg::ShaderStages::Fragment;
    pass.read(ids.scene, rg::Access::StorageRead, kStages);
    readCull(pass);
    pass.read(ids.bsdfLuts, rg::Access::StorageRead, kLit);
    pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kLit);
    pass.read(ids.tlasTransmissive, rg::Access::AccelerationStructureRead, kLit);
    pass.read(ids.radianceCache, rg::Access::StorageRead, kLit);
    readSky(pass, kLit);
    pass.read(ids.depth, rg::Access::DepthAttachmentRead);
    if (!scratchParticles.empty()) {
        pass.read(ids.gbuffer[0], rg::Access::StorageRead, kFragment);
    }
    ids.reactive = pass.write(ids.reactive, rg::Access::ColorAttachmentWrite);
    return pass.write(translucent, rg::Access::ColorAttachmentWrite);
}

void Renderer::Impl::declareTranslucent() {
    if (refracting) { // declareDirectAndIndirect() traced it.
        if (nativeSurfaces && !ultraTransmission) {
            declareGlassFill();
        }
        declareGlassImage();
        declareTranslucentComposite(ids.refraction.layer);
    }
    if (!scratchParticles.empty() ||
        std::ranges::any_of(translucentDraws, &TranslucentDraw::blend)) {
        ids.blended = declareBlending();
        declareTranslucentComposite(ids.blended);
    }
}

void Renderer::Impl::declareGlassFill() {
    auto pass = graph.addPass("glass_fill", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
        c.commands().bindPipeline(pipelines.glassFill);
        c.commands().pushConstants(refractionParams(c));
        c.commands().dispatch(groups[0], groups[1], 1);
    });
    auto& r = ids.refraction;
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.diTiles, rg::Access::StorageRead, kCompute);
    pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
    for (const rg::TextureId t : {r.visibility, r.reflection}) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    for (rg::TextureId* t : {&r.layer, &r.guide, &r.through, &r.place, &r.mirrored}) {
        *t = pass.write(*t, rg::Access::StorageWrite, kCompute);
    }
}

void Renderer::Impl::declareGlassImage() {
    auto pass = graph.addPass("glass_image", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
        const auto& r = ids.refraction;
        c.commands().bindPipeline(pipelines.glassImage);
        c.commands().pushConstants(gpu::GlassImageParams{.frame = frameAddress,
                                                         .visibility = storageSlot(c, r.visibility),
                                                         .translucent = storageSlot(c, r.layer),
                                                         .reflection = storageSlot(c, r.reflection),
                                                         .through = storageSlot(c, r.through),
                                                         .place = storageSlot(c, r.place),
                                                         .radiance = storageSlot(c, ids.radiance)});
        c.commands().dispatch(groups[0], groups[1], 1);
    });
    auto& r = ids.refraction;
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    for (const rg::TextureId t : {r.visibility, r.reflection, r.through, r.place, ids.radiance}) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    r.layer = pass.write(r.layer, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareTranslucentComposite(rg::TextureId translucent) {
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

// SPDX-License-Identifier: Apache-2.0
// Translucency (docs/rendering.md §9.1, §9.2): the nearest refracting surface per pixel through a
// prepass and a compute resolve, blended instances and particles drawn back to front over it, then
// composited into the resolved opaque radiance before TAAU.

#include "history_textures.hpp"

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
/// Edge of the blocks of which one pixel follows the reflections, where a network denoises.
constexpr std::uint32_t kReflectionBlock = 4;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};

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

Result<void> Renderer::Impl::ensureTranslucentHistory(platform::Extent extent) {
    const std::uint32_t slotCount = std::max(translucentSlotCount, 1U);
    const bool growGain = translucentGainCapacity < slotCount;
    const bool createTextures = !translucentHistory[0].texture.isValid();
    if (!growGain && !createTextures) {
        return {};
    }
    translucentValid = false;
    if (createTextures) {
        const std::array sets{&translucentHistory, &translucentInstances, &translucentAnchors,
                              &translucentThrough};
        constexpr std::array kFormats{rhi::Format::Rgba32Float, rhi::Format::R32Uint,
                                      rhi::Format::Rgba32Float, rhi::Format::Rgba16Float};
        constexpr std::array<std::string_view, 4> kNames{
            "translucent_history", "translucent_instances", "translucent_anchors",
            "translucent_through"};
        auto next = allocateHistoryTextures<8>(*device, [&](std::size_t i) {
            const auto kind = i % sets.size();
            // Only a lighting grid has `through`.
            const bool absent = kind == 3 && lightingDivisor == 1;
            return rhi::TextureDesc{.width = absent ? 1 : extent.width,
                                    .height = absent ? 1 : extent.height,
                                    .format = kFormats.at(kind),
                                    .usage = rhi::TextureUsage::Storage,
                                    .category = rhi::MemoryCategory::TransientTargets,
                                    .debugName = kNames.at(kind)};
        });
        if (!next) {
            return std::unexpected(next.error());
        }
        if (auto samples = ensurePixelSamples(glassSamples, "glass_samples"); !samples) {
            retireHistoryTextures(*device, *next);
            return samples;
        }
        for (std::size_t i = 0; i < sets.size(); ++i) {
            *sets.at(i) = {next->at(i), next->at(i + sets.size())};
        }
    }
    if (growGain) {
        // The gain buffer is a float per stable slot: replacing it after its successor exists
        // costs no meaningful budget, and a failure keeps the complete texture set for the retry.
        const std::uint32_t capacity = std::max(slotCount * 2U, 64U);
        auto buffer = device->createBuffer(
            rhi::BufferDesc{.size = std::uint64_t{capacity} * sizeof(float),
                            .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst,
                            .category = rhi::MemoryCategory::TransientTargets,
                            .debugName = "translucent_gain"});
        if (!buffer) {
            return std::unexpected(buffer.error());
        }
        device->destroyBuffer(translucentGain.buffer);
        translucentGain = {.buffer = *buffer};
        translucentGainCapacity = capacity;
    }
    return {};
}

// The nearest refracting surface of each pixel (docs/rendering.md §9.2): the prepass writes its
// visibility and motion and joins its depth to the opaque depth.
void Renderer::Impl::declareRefractionPrepass() {
    using U = rhi::TextureUsage;
    auto& r = ids.refraction;
    const bool sparse = lightingDivisor > 1;
    const bool separate = sparse || neural();
    rg::TextureId visibility = createTarget(rhi::Format::Rg32Uint, U::ColorAttachment | U::Storage,
                                            "translucent_visibility");
    if (separate) {
        // resolve writes ids.motion at the same time; a network needs both.
        r.frameMotion = createTarget(rhi::Format::Rg32Float, U::ColorAttachment | U::Storage,
                                     "translucent_motion");
    }
    rg::TextureId& motion = separate ? r.frameMotion : ids.motion;
    {
        auto pass = graph.addPass(
            "translucent_prepass", rhi::QueueType::Graphics,
            [this, visibility, separate](rg::PassContext& c) {
                const auto invalid = std::bit_cast<float>(gpu::kInvalidInstance);
                const std::array colors{
                    rhi::ColorAttachment{.texture = c.texture(visibility),
                                         .clearColor = {invalid, invalid, 0.0F, 0.0F}},
                    rhi::ColorAttachment{
                        .texture = c.texture(separate ? ids.refraction.frameMotion : ids.motion),
                        .load = separate ? rhi::LoadOp::Clear : rhi::LoadOp::Load}};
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
                    drawCullSlot(c, draw.slot, draw.taskBase);
                }
                c.commands().endRendering();
            });
        pass.read(ids.scene, rg::Access::StorageRead,
                  rg::ShaderStages::Mesh | rg::ShaderStages::Fragment);
        readCull(pass);
        visibility = pass.write(visibility, rg::Access::ColorAttachmentWrite);
        motion = pass.write(motion, rg::Access::ColorAttachmentWrite);
        ids.depth = pass.write(ids.depth, rg::Access::DepthAttachmentWrite);
    }
    r.frameVisibility = visibility;
    if (sparse) {
        swapGrids();
        declareGlassInputs();
        swapGrids();
    } else {
        r.visibility = visibility;
    }
}

void Renderer::Impl::recordRefractionTrace(rg::PassContext& c) {
    const bool network = neural();
    const bool sparse = lightingDivisor > 1;
    const auto& t = ids.refraction;
    const bool split = network && !ultraTransmission;
    gpu::TranslucentResolveParams params{.frame = frameAddress,
                                         .visibility = storageSlot(c, t.visibility),
                                         .translucent = storageSlot(c, t.layer),
                                         .guide = storageSlot(c, t.guide),
                                         .reflection = storageSlot(c, t.reflection),
                                         .anchor = network ? 0 : storageSlot(c, t.anchorsOut),
                                         .feedback = textureFeedbackAddress(c),
                                         .tiles = device->bufferAddress(c.buffer(ids.diTiles))};
    if (sparse) {
        params.whole = otherGrid.address;
        params.opaque = storageSlot(c, otherGrid.visibility);
        params.through = storageSlot(c, t.through);
        params.place = storageSlot(c, t.place);
        params.seen = seenLight(c);
    }
    if (network) {
        params.whole = frameAddress;
        params.opaque = storageSlot(c, ids.visibility);
        params.through = storageSlot(c, t.through);
        params.place = storageSlot(c, t.place);
        params.block = kReflectionBlock;
    }
    if (split) {
        // First, as its threads take longest: the others keep the GPU busy meanwhile.
        c.commands().bindPipeline(pipelines.networkReflection);
        c.commands().pushConstants(params);
        c.commands().dispatch((groups[0] + kReflectionBlock - 1) / kReflectionBlock,
                              (groups[1] + kReflectionBlock - 1) / kReflectionBlock, 1);
    }
    c.commands().bindPipeline(split ? pipelines.networkGlass : pipelines.translucentResolve);
    c.commands().pushConstants(params);
    c.commands().dispatch(groups[0], groups[1], split ? 1 : 2);
}

// Shades that surface into `layer`, clearing the pixels without one; into a target of its own with
// a lighting grid.
void Renderer::Impl::declareRefractionTrace(rg::TextureId layer) {
    using U = rhi::TextureUsage;
    auto& r = ids.refraction;
    swapGrids();
    r.layer = lightingDivisor > 1 || neural()
                  ? createTarget(rhi::Format::Rgba16Float, U::Storage, "lit_translucent")
                  : layer;
    const auto import = [&](const HistoryTexture& h, std::string_view name) {
        return graph.importTexture(
            h.texture,
            rg::ImportDesc{.state = h.written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    const std::uint32_t out = 1 - historyParity;
    const bool network = neural();
    if (!network) {
        r.anchorsIn = import(translucentAnchors.at(historyParity), "translucent_anchors");
        // Written whole: what it held needs no hand-over between queues.
        r.anchorsOut = graph.importTexture(translucentAnchors.at(out).texture,
                                           rg::ImportDesc{.name = "translucent_anchors"});
    }
    r.guide = createTarget(rhi::Format::Rgba16Float, U::Storage, "translucent_guide");
    r.reflection = createTarget(rhi::Format::Rgba16Float, U::Storage, "translucent_reflection");
    const bool sparse = lightingDivisor > 1;
    if (sparse || network) {
        r.through = createTarget(rhi::Format::Rgba16Float, U::Storage, "translucent_through");
        r.place = createTarget(network ? rhi::Format::Rgba32Float : rhi::Format::Rg32Float,
                               U::Storage, "translucent_place");
    }
    {
        auto pass = addLightingPass(
            "translucent_resolve", [this](rg::PassContext& c) { recordRefractionTrace(c); },
            sparse ? rhi::QueueType::AsyncCompute : rhi::QueueType::Graphics);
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
        r.layer = pass.write(r.layer, rg::Access::StorageWrite, kCompute);
        r.guide = pass.write(r.guide, rg::Access::StorageWrite, kCompute);
        r.reflection = pass.write(r.reflection, rg::Access::StorageWrite, kCompute);
        if (!network) {
            r.anchorsOut = pass.write(r.anchorsOut, rg::Access::StorageWrite, kCompute);
        }
        if (sparse || network) {
            pass.read(network ? ids.visibility : otherGrid.visibility, rg::Access::StorageRead,
                      kCompute);
            r.through = pass.write(r.through, rg::Access::StorageWrite, kCompute);
            r.place = pass.write(r.place, rg::Access::StorageWrite, kCompute);
        }
        if (sparse) {
            readSeenLight(pass);
        }
        writeTextureFeedback(pass);
    }
    swapGrids();
}

// Each instance's gain of the previous frame; 1 in the first.
void Renderer::Impl::declareGlassGain() {
    auto& r = ids.refraction;
    r.gain = graph.importBuffer(
        translucentGain.buffer,
        rg::ImportDesc{.state = translucentGain.written ? kComputeRead : rg::ResourceState{},
                       .name = "translucent_gain"});
    if (translucentGain.written) {
        return;
    }
    const std::uint64_t gainBytes = std::uint64_t{translucentGainCapacity} * sizeof(float);
    auto pass = graph.addPass(
        "translucent_gain_init", rhi::QueueType::Graphics, [this, gainBytes](rg::PassContext& c) {
            c.commands().fillBuffer(c.buffer(ids.refraction.gain), 0, gainBytes,
                                    std::bit_cast<std::uint32_t>(1.0F));
        });
    r.gain = pass.write(r.gain, rg::Access::TransferDst);
}

void Renderer::Impl::importRefractionHistory() {
    auto& r = ids.refraction;
    const auto import = [&](const HistoryTexture& h, std::string_view name) {
        return graph.importTexture(
            h.texture,
            rg::ImportDesc{.state = h.written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    const std::uint32_t out = 1 - historyParity;
    r.historyIn = import(translucentHistory.at(historyParity), "translucent_history");
    r.historyOut = import(translucentHistory.at(out), "translucent_history");
    r.instancesIn = import(translucentInstances.at(historyParity), "translucent_instances");
    r.instancesOut = import(translucentInstances.at(out), "translucent_instances");
    if (lightingDivisor > 1) {
        r.throughIn = import(translucentThrough.at(historyParity), "translucent_through");
        r.throughOut = import(translucentThrough.at(out), "translucent_through");
    }
}

gpu::TranslucentDenoiseParams Renderer::Impl::refractionDenoiseParams(const rg::PassContext& c,
                                                                      std::uint32_t valid,
                                                                      std::uint32_t slotCount,
                                                                      std::uint32_t step) const {
    const bool sparse = lightingDivisor > 1;
    const auto& t = ids.refraction;
    gpu::TranslucentDenoiseParams p{.frame = frameAddress,
                                    .visibility = storageSlot(c, t.visibility),
                                    .guide = storageSlot(c, t.guide),
                                    .layer = storageSlot(c, t.layer),
                                    .scratch = storageSlot(c, t.scratch),
                                    .motion = storageSlot(c, sparse ? t.motion : ids.motion),
                                    .reactive = storageSlot(c, sparse ? t.reactive : ids.reactive),
                                    .historyIn = storageSlot(c, t.historyIn),
                                    .historyOut = storageSlot(c, t.historyOut),
                                    .instancesIn = storageSlot(c, t.instancesIn),
                                    .instancesOut = storageSlot(c, t.instancesOut),
                                    .historyValid = valid,
                                    .reflection = storageSlot(c, t.reflection),
                                    .energy = device->bufferAddress(c.buffer(t.energy)),
                                    .gain = device->bufferAddress(c.buffer(t.gain)),
                                    .instanceCount = slotCount,
                                    .step = step,
                                    .anchorIn = storageSlot(c, t.anchorsIn),
                                    .anchorOut = storageSlot(c, t.anchorsOut)};
    if (sparse) {
        p.through = storageSlot(c, t.through);
        p.throughIn = storageSlot(c, t.throughIn);
        p.throughOut = storageSlot(c, t.throughOut);
    }
    return p;
}

// The translucent denoiser: filters what declareRefractionTrace left into `translucent`.
void Renderer::Impl::declareRefraction(rg::TextureId& translucent, bool reset) {
    using U = rhi::TextureUsage;
    auto& r = ids.refraction;
    const bool sparse = lightingDivisor > 1;
    if (!sparse) {
        declareRefractionPrepass();
        declareRefractionTrace(translucent);
    } else {
        declareGlassGather(reset);
    }
    swapGrids();
    rg::TextureId& motion = sparse ? r.motion : ids.motion;
    rg::TextureId& reactive = sparse ? r.reactive : ids.reactive;
    importRefractionHistory();
    r.scratch = createTarget(rhi::Format::Rgba16Float, U::Storage, "translucent_scratch");
    const std::uint32_t slotCount = std::max(translucentSlotCount, 1U);
    const std::uint64_t energyBytes = std::uint64_t{slotCount} * 2 * sizeof(std::uint32_t);
    r.energy = graph.createBuffer(
        rhi::BufferDesc{.size = energyBytes,
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst,
                        .category = rhi::MemoryCategory::TransientTargets,
                        .debugName = "translucent_energy"});
    declareGlassGain();
    // A dynamic-resolution step moves every pixel's footprint: restart the history.
    const platform::Extent previous = sparse ? prevLightingExtent : prevInternalExtent;
    const std::uint32_t valid = !reset && translucentValid && frameExtent == previous ? 1U : 0U;
    const auto params = [this, valid, slotCount](const rg::PassContext& c, std::uint32_t step) {
        return refractionDenoiseParams(c, valid, slotCount, step);
    };
    {
        auto pass = graph.addPass("translucent_energy_clear", rhi::QueueType::Graphics,
                                  [this, energyBytes](rg::PassContext& c) {
                                      c.commands().fillBuffer(c.buffer(ids.refraction.energy), 0,
                                                              energyBytes, 0);
                                  });
        r.energy = pass.write(r.energy, rg::Access::TransferDst);
    }
    {
        auto pass = addLightingPass("translucent_temporal", [this, params](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.translucentTemporal);
            c.commands().pushConstants(params(c, 0));
            c.commands().dispatch(groups[0], groups[1], 1);
        });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        for (const rg::TextureId t : {r.visibility, r.guide, r.layer, r.reflection, r.historyIn,
                                      r.instancesIn, r.anchorsIn, r.anchorsOut}) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
        // Refracting pixels whose anchor is found take its motion (TAAU reads it too).
        motion = pass.write(motion, rg::Access::StorageWrite, kCompute);
        reactive = pass.write(reactive, rg::Access::StorageWrite, kCompute);
        r.historyOut = pass.write(r.historyOut, rg::Access::StorageWrite, kCompute);
        r.instancesOut = pass.write(r.instancesOut, rg::Access::StorageWrite, kCompute);
        r.energy = pass.write(r.energy, rg::Access::StorageWrite, kCompute);
        if (sparse) {
            pass.read(r.through, rg::Access::StorageRead, kCompute);
            pass.read(r.throughIn, rg::Access::StorageRead, kCompute);
            r.throughOut = pass.write(r.throughOut, rg::Access::StorageWrite, kCompute);
        }
    }
    {
        auto pass = graph.addPass("translucent_gain", rhi::QueueType::Graphics,
                                  [this, params, slotCount](rg::PassContext& c) {
                                      c.commands().bindPipeline(pipelines.translucentGain);
                                      c.commands().pushConstants(params(c, 0));
                                      c.commands().dispatch((slotCount + 63) / 64, 1, 1);
                                  });
        pass.read(r.energy, rg::Access::StorageRead, kCompute);
        r.gain = pass.write(r.gain, rg::Access::StorageWrite, kCompute);
    }
    // Steps 1, 2 and 4 filter the temporal result (historyOut) into the layer, scratch and the
    // layer again; step 4 adds the reflection.
    for (const std::uint32_t step : {1U, 2U, 4U}) {
        auto pass =
            addLightingPass("translucent_spatial", [this, params, step](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.translucentSpatial);
                c.commands().pushConstants(params(c, step));
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(r.visibility, rg::Access::StorageRead, kCompute);
        pass.read(r.guide, rg::Access::StorageRead, kCompute);
        pass.read(r.reflection, rg::Access::StorageRead, kCompute); // Step 4 only; read-only.
        pass.read(r.anchorsOut, rg::Access::StorageRead, kCompute); // Smooth glass guide.
        if (sparse) {
            pass.read(r.throughOut, rg::Access::StorageRead, kCompute);
        }
        if (step == 2) {
            pass.read(r.layer, rg::Access::StorageRead, kCompute);
            r.scratch = pass.write(r.scratch, rg::Access::StorageWrite, kCompute);
        } else {
            pass.read(step == 1 ? r.historyOut : r.scratch, rg::Access::StorageRead, kCompute);
            r.layer = pass.write(r.layer, rg::Access::StorageWrite, kCompute);
        }
        if (step == 1) {
            pass.read(r.gain, rg::Access::StorageRead, kCompute);
        }
    }
    graph.exportBuffer(r.gain, kComputeRead);
    for (const rg::TextureId t :
         {r.historyIn, r.historyOut, r.instancesIn, r.instancesOut, r.anchorsIn, r.anchorsOut}) {
        graph.exportTexture(t, kComputeRead);
    }
    swapGrids();
    if (sparse) {
        graph.exportTexture(r.throughIn, kComputeRead);
        graph.exportTexture(r.throughOut, kComputeRead);
        declareGlassUpsample(translucent);
    } else {
        translucent = r.layer;
    }
}

// Blended instances and particles, back to front over the refracting layer (or a cleared one),
// tested against the opaque and refracting depth (docs/rendering.md §9.1, §9.3).
// `over`: over what `translucent` holds, which it clears otherwise.
void Renderer::Impl::declareBlending(rg::TextureId& translucent, bool over) {
    auto pass = graph.addPass(
        "translucent", rhi::QueueType::Graphics, [this, translucent, over](rg::PassContext& c) {
            const std::array colors{
                rhi::ColorAttachment{.texture = c.texture(translucent),
                                     .load = over ? rhi::LoadOp::Load : rhi::LoadOp::Clear},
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
                    drawCullSlot(c, draw.slot, draw.taskBase);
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
    translucent = pass.write(translucent, rg::Access::ColorAttachmentWrite);
    ids.reactive = pass.write(ids.reactive, rg::Access::ColorAttachmentWrite);
}

void Renderer::Impl::declareTranslucent(bool reset) {
    if (translucentDraws.empty() && scratchParticles.empty()) {
        return;
    }
    using U = rhi::TextureUsage;
    const bool blending =
        !scratchParticles.empty() || std::ranges::any_of(translucentDraws, &TranslucentDraw::blend);
    if (refracting && neural()) { // declareDirectAndIndirect() traced it.
        declareGlassImage();
        declareTranslucentComposite(ids.refraction.layer);
        if (!blending) {
            return;
        }
    }
    rg::TextureId translucent =
        createTarget(rhi::Format::Rgba16Float, U::ColorAttachment | U::Storage, "translucent");
    if (refracting && !neural()) {
        declareRefraction(translucent, reset);
    }
    if (blending) {
        declareBlending(translucent, refracting && !neural());
    }
    declareTranslucentComposite(translucent);
}

void Renderer::Impl::declareGlassImage() {
    auto pass = graph.addPass("glass_image", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
        const auto& r = ids.refraction;
        c.commands().bindPipeline(pipelines.glassImage);
        c.commands().pushConstants(
            gpu::GlassImageParams{.frame = frameAddress,
                                  .visibility = storageSlot(c, r.frameVisibility),
                                  .translucent = storageSlot(c, r.layer),
                                  .reflection = storageSlot(c, r.reflection),
                                  .through = storageSlot(c, r.through),
                                  .place = storageSlot(c, r.place),
                                  .radiance = storageSlot(c, ids.radiance)});
        c.commands().dispatch(groups[0], groups[1], 1);
    });
    auto& r = ids.refraction;
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    for (const rg::TextureId t :
         {r.frameVisibility, r.reflection, r.through, r.place, ids.radiance}) {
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

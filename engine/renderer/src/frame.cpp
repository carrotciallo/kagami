// SPDX-License-Identifier: Apache-2.0
// Frame declaration (docs/prototype.md §3.2): TLAS build, VisBuffer, resolve, direct and
// indirect lighting (or, in Converge mode, the reference path tracer of docs/rendering.md §3.3),
// and the output (output.cpp). Accumulation is in accumulation.cpp and the history allocation in
// resources.cpp. Every resource transition is derived by the render graph (Charter §8).

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/log.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <iterator>
#include <numbers>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
// Effective emitter count above which ReSTIR DI reuses reservoirs over time and space (§4.2).
constexpr double kDiReuseEmitters = 128.0;
constexpr rhi::TextureUsage kReadable = rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc;

/// A lamp with less than this share of the power of all lamps is one among many.
constexpr double kLampAmongMany = 0.5;

/// True for a sun whose disc is brighter than f16 can hold.
[[nodiscard]] bool beyondHalf(const LightDesc& light) {
    const float sine = std::sin(light.angularRadius);
    return light.type == LightType::Directional && sine > 0.0F &&
           light.intensity > 65504.0F * std::numbers::pi_v<float> * sine * sine;
}

[[nodiscard]] std::vector<LightDesc> directionalOf(std::span<const LightDesc> lights) {
    std::vector<LightDesc> result;
    std::ranges::copy_if(lights, std::back_inserter(result),
                         [](const LightDesc& l) { return l.type == LightType::Directional; });
    return result;
}

} // namespace

gpu::SignalSlots Renderer::Impl::signalSlots(const rg::PassContext& context) const {
    return signalSlots(context, ids.signals);
}

gpu::SignalSlots Renderer::Impl::signalSlots(const rg::PassContext& context,
                                             const std::array<rg::TextureId, 7>& signals) const {
    // The frame itself holds no light where the lighting grid does.
    const auto light = [&](rg::TextureId t) {
        return t.isValid() ? storageSlot(context, t) : gpu::kNoSignal;
    };
    return {.diffuse = light(signals[0]),
            .specular = light(signals[1]),
            .diffuseAlbedo = storageSlot(context, signals[2]),
            .specularAlbedo = storageSlot(context, signals[3]),
            .emission = light(signals[4]),
            .direct = light(signals[5]),
            .direction = light(signals[6]),
            .marks = ids.marks.isValid() ? device->bufferAddress(context.buffer(ids.marks)) : 0};
}

void Renderer::Impl::addToSignals(rg::PassBuilder& pass) {
    pass.read(ids.signals[2], rg::Access::StorageRead, kCompute);
    pass.read(ids.signals[3], rg::Access::StorageRead, kCompute);
    ids.signals[0] = pass.write(ids.signals[0], rg::Access::StorageWrite, kCompute);
    ids.signals[1] = pass.write(ids.signals[1], rg::Access::StorageWrite, kCompute);
    ids.marks = pass.write(ids.marks, rg::Access::StorageShared, kCompute);
}

gpu::GBufferSlots Renderer::Impl::gbufferSlots(const rg::PassContext& context) const {
    // Those that only lighting reads exist once, at its extent.
    const auto lit = [&](std::size_t i) {
        return ids.gbuffer.at(i).isValid() ? storageSlot(context, ids.gbuffer.at(i))
                                           : gpu::kNoSignal;
    };
    return {storageSlot(context, ids.gbuffer[0]),
            storageSlot(context, ids.gbuffer[1]),
            lit(2),
            lit(3),
            lit(4),
            storageSlot(context, ids.visibility)};
}

rg::TextureId Renderer::Impl::createTarget(rhi::Format format, rhi::TextureUsage usage,
                                           std::string_view name) {
    return graph.createTexture(rhi::TextureDesc{.width = allocExtent.width,
                                                .height = allocExtent.height,
                                                .format = format,
                                                .usage = usage,
                                                .category = rhi::MemoryCategory::TransientTargets,
                                                .debugName = name});
}

rg::TextureId Renderer::Impl::createNativeTarget(rhi::Format format, rhi::TextureUsage usage,
                                                 std::string_view name) {
    return graph.createTexture(rhi::TextureDesc{.width = nativeExtent.width,
                                                .height = nativeExtent.height,
                                                .format = format,
                                                .usage = usage,
                                                .category = rhi::MemoryCategory::TransientTargets,
                                                .debugName = name});
}

void Renderer::Impl::declareTlas(const FrameSlot& slot) {
    // docs/prototype.md §5.4: instances go up on the logical transfer queue and the TLAS is
    // rebuilt on async compute; the graph derives ownership transfers and cross-queue waits.
    frameBuiltAccelerationStructures = true;
    const std::uint64_t instanceBytes =
        std::uint64_t{std::max(tlasInstanceCount, 1U)} * sizeof(rhi::AccelerationStructureInstance);
    {
        const rg::BufferId staging =
            graph.importBuffer(slot.instanceStaging, rg::ImportDesc{.name = "tlas_staging"});
        ids.instances =
            graph.importBuffer(slot.instanceBuffer, rg::ImportDesc{.name = "tlas_instances"});
        auto pass =
            graph.addPass("upload_instances", rhi::QueueType::Transfer,
                          [staging, this, instanceBytes](rg::PassContext& c) {
                              c.commands().copyBuffer(c.buffer(staging), 0, c.buffer(ids.instances),
                                                      0, instanceBytes);
                          });
        pass.read(staging, rg::Access::TransferSrc);
        ids.instances = pass.write(ids.instances, rg::Access::TransferDst);
    }
    ids.tlas = graph.importAccelerationStructure(slot.tlas, rg::ImportDesc{.name = "tlas"});
    ids.tlasScratch = graph.createBuffer(
        rhi::BufferDesc{.size = device->accelerationStructureSizes(slot.tlas).buildScratch,
                        .usage = rhi::BufferUsage::AccelerationStructureScratch,
                        .category = rhi::MemoryCategory::AccelerationStructures,
                        .debugName = "tlas_scratch"});
    // Shadow-ray transmittance walks (docs/rendering.md §8.3) trace the transmissive instances
    // alone: in the full TLAS a query that hits none still visits every instance node along the
    // ray.
    ids.tlasTransmissive = graph.importAccelerationStructure(
        slot.tlasTransmissive, rg::ImportDesc{.name = "tlas_transmissive"});
    rg::BufferId transmissiveScratch = graph.createBuffer(rhi::BufferDesc{
        .size = device->accelerationStructureSizes(slot.tlasTransmissive).buildScratch,
        .usage = rhi::BufferUsage::AccelerationStructureScratch,
        .category = rhi::MemoryCategory::AccelerationStructures,
        .debugName = "tlas_transmissive_scratch"});
    auto pass = graph.addPass(
        "build_tlas", rhi::QueueType::AsyncCompute,
        [this, transmissiveScratch](rg::PassContext& c) {
            c.commands().buildTlas(c.accelerationStructure(ids.tlas), c.buffer(ids.instances), 0,
                                   tlasInstanceCount, rhi::BuildMode::Build,
                                   c.buffer(ids.tlasScratch), 0);
            c.commands().buildTlas(
                c.accelerationStructure(ids.tlasTransmissive), c.buffer(ids.instances),
                std::uint64_t{tlasInstanceCount - transmissiveInstances} *
                    sizeof(rhi::AccelerationStructureInstance),
                transmissiveInstances, rhi::BuildMode::Build, c.buffer(transmissiveScratch), 0);
        });
    for (const rg::AccelerationStructureId id : scratchBlas) {
        pass.read(id, rg::Access::AccelerationStructureBuildRead);
        graph.exportAccelerationStructure(
            id, rg::ResourceState{.access = rg::Access::AccelerationStructureBuildRead,
                                  .queue = rhi::QueueType::AsyncCompute});
    }
    pass.read(ids.instances, rg::Access::AccelerationStructureBuildInput);
    ids.tlasScratch = pass.write(ids.tlasScratch, rg::Access::AccelerationStructureScratch);
    ids.tlas = pass.write(ids.tlas, rg::Access::AccelerationStructureWrite);
    transmissiveScratch = pass.write(transmissiveScratch, rg::Access::AccelerationStructureScratch);
    ids.tlasTransmissive = pass.write(ids.tlasTransmissive, rg::Access::AccelerationStructureWrite);
}

void Renderer::Impl::declareGeometry(bool readbackDepth) {
    using U = rhi::TextureUsage;
    ids.visibility =
        createTarget(rhi::Format::Rg32Uint, U::ColorAttachment | kReadable, "visibility");
    ids.motion =
        createTarget(rhi::Format::Rg32Float, U::ColorAttachment | kReadable | U::Sampled, "motion");
    ids.reactive = createTarget(rhi::Format::R8Unorm, U::ColorAttachment | U::Storage | U::Sampled,
                                "reactive");
    // Sampled: fog_tiles reads it (docs/rendering.md §4.5).
    // Readback::Denoiser copies the signals and the position and normal G-buffers (readback.cpp).
    const rhi::TextureUsage dn = has(frameReadbacks, Readback::Denoiser) ? kReadable : U::Storage;
    // A lighting grid serves frames that have no time for 16 bytes of radiance per pixel.
    // Only a sun's disc needs more than f16 holds, and compose clamps the odd brighter lamp.
    const bool wide = lightingDivisor == 1 || has(frameReadbacks, Readback::Radiance) ||
                      std::ranges::any_of(frameLights, beyondHalf);
    radianceFormat = wide ? rhi::Format::Rgba32Float : rhi::Format::Rgba16Float;
    const rhi::TextureUsage depthUsage = readbackDepth
                                             ? (U::DepthAttachment | U::Sampled | U::TransferSrc)
                                             : (U::DepthAttachment | U::Sampled);
    ids.depth = createTarget(rhi::Format::D32Float, depthUsage, "depth");
    ids.gbuffer = {createTarget(rhi::Format::Rgba32Float, dn, "gbuffer_position"),
                   createTarget(rhi::Format::Rgba16Float, dn | U::Sampled, "gbuffer_normal"),
                   {},
                   {},
                   {}};
    const auto signal = [&](rhi::TextureUsage usage, std::string_view name) {
        return createTarget(rhi::Format::Rgba16Float, usage, name);
    };
    ids.signals[2] = signal(dn | U::Sampled, "diff_albedo");
    ids.signals[3] = signal(dn | U::Sampled, "spec_albedo");
    ids.signals[4] = signal(dn, "emission");
    if (lightingDivisor == 1) {
        ids.gbuffer[2] = createTarget(rhi::Format::Rgba16Float, U::Storage, "gbuffer_geometric");
        ids.gbuffer[3] = createTarget(rhi::Format::Rgba16Float, U::Storage, "gbuffer_albedo");
        ids.gbuffer[4] = createTarget(rhi::Format::R16Float, U::Storage, "gbuffer_lod_offset");
        ids.signals[0] = signal(dn, "diff_radiance");
        ids.signals[1] = signal(dn, "spec_radiance");
        ids.signals[5] = signal(dn, "direct_radiance");
    }
    ids.radiance = createTarget(radianceFormat, kReadable, "radiance");

    declareVisBuffer("visbuffer", occlusion.active ? gpu::kCullPhase1 : gpu::kCullFrustum);
    if (occlusion.active) {
        declareOcclusionPhase2();
    }
}

void Renderer::Impl::declareVisBuffer(std::string_view name, std::uint32_t phase) {
    auto pass = graph.addPass(name, rhi::QueueType::Graphics, [this, phase](rg::PassContext& c) {
        // Phase 2 of the occlusion cull adds to phase 1's targets (docs/geometry.md §4.2).
        const rhi::LoadOp load = phase == gpu::kCullPhase2 ? rhi::LoadOp::Load : rhi::LoadOp::Clear;
        const auto invalid = std::bit_cast<float>(gpu::kInvalidInstance);
        const std::array colors{rhi::ColorAttachment{.texture = c.texture(ids.visibility),
                                                     .load = load,
                                                     .clearColor = {invalid, invalid, 0.0F, 0.0F}}};
        const rhi::DepthAttachment depthAttachment{.texture = c.texture(ids.depth), .load = load};
        c.commands().beginRendering(rhi::RenderingDesc{.colors = colors,
                                                       .depth = &depthAttachment,
                                                       .width = frameExtent.width,
                                                       .height = frameExtent.height});
        // Draws by bucket (docs/rendering.md §8.1, §8.2): opaque then alpha cutout, each
        // back-face culled for single-sided and unculled for double-sided instances.
        // instance_cull fills each draw slot (cull.cpp); empty buckets have no draws. Phase 2
        // draws its own copy of the slots and task items.
        const bool late = phase == gpu::kCullPhase2;
        const std::uint32_t slotOffset = late ? drawSlotCount : 0;
        const std::uint32_t taskOffset = late ? taskCapacity : 0;
        const gpu::OcclusionParams cull = occlusionParams(c, phase);
        const gpu::DeviceAddress counter = device->bufferAddress(c.buffer(ids.drawnMeshlets));
        for (std::size_t slot = 0; slot < visDraws.size(); ++slot) {
            const VisDraw draw = visDraws[slot];
            const bool masked = draw.bucket >= visBucket(true, false);
            const bool doubleSided = (draw.bucket % 2U) != 0U;
            c.commands().bindPipeline(masked ? pipelines.visbufferMasked : pipelines.visbuffer);
            c.commands().setCullMode(doubleSided ? rhi::CullMode::None : rhi::CullMode::Back);
            c.commands().pushConstants(gpu::VisBufferParams{.frame = frameAddress,
                                                            .taskBase = taskOffset + draw.taskBase,
                                                            .drawnMeshlets = counter,
                                                            .lodScale = lodScale,
                                                            .occlusion = cull});
            drawCullSlot(c, slotOffset + static_cast<std::uint32_t>(slot));
        }
        c.commands().endRendering();
    });
    constexpr auto kTask = rg::ShaderStages::Task;
    pass.read(ids.scene, rg::Access::StorageRead,
              kTask | rg::ShaderStages::Mesh | rg::ShaderStages::Fragment);
    readCull(pass);
    if (phase == gpu::kCullPhase1) {
        pass.read(ids.visibilityWords, rg::Access::StorageRead, kTask);
    } else if (phase == gpu::kCullPhase2) {
        pass.read(ids.hiz, rg::Access::StorageRead, kTask);
        ids.visibilityWords = pass.write(ids.visibilityWords, rg::Access::StorageWrite, kTask);
    }
    ids.drawnMeshlets = pass.write(ids.drawnMeshlets, rg::Access::StorageWrite, kTask);
    ids.visibility = pass.write(ids.visibility, rg::Access::ColorAttachmentWrite);
    ids.depth = pass.write(ids.depth, rg::Access::DepthAttachmentWrite);
}

void Renderer::Impl::readShading(rg::PassBuilder& pass) const {
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.bsdfLuts, rg::Access::StorageRead, kCompute);
    pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
    pass.read(ids.tlasTransmissive, rg::Access::AccelerationStructureRead, kCompute);
    for (const rg::TextureId t : ids.gbuffer) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    // loadGBuffer re-evaluates extended materials from the VisBuffer (docs/rendering.md §3.1).
    pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
    readSky(pass);
}

void Renderer::Impl::declareBsdfLuts() {
    // docs/rendering.md §3.1: the BSDF compensation LUTs are generated once, by the first frame.
    ids.bsdfLuts = graph.importBuffer(
        bsdfLuts, rg::ImportDesc{.state = bsdfLutsWritten ? kComputeRead : rg::ResourceState{},
                                 .name = "bsdf_luts"});
    if (!bsdfLutsWritten) {
        auto pass =
            graph.addPass("bsdf_luts", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                // One DFG (A, B) entry per cell, entering/exiting E_t for every IOR slice, and the
                // sheen albedo.
                constexpr std::uint32_t kEntries =
                    gpu::kBsdfLutSize * gpu::kBsdfLutSize * (2 + (2 * gpu::kBsdfLutIorCount));
                c.commands().bindPipeline(pipelines.bsdfLuts);
                c.commands().pushConstants(
                    gpu::BsdfLutParams{.luts = device->bufferAddress(c.buffer(ids.bsdfLuts))});
                c.commands().dispatch((kEntries + 63) / 64, 1, 1);
            });
        ids.bsdfLuts = pass.write(ids.bsdfLuts, rg::Access::StorageWrite, kCompute);
        graph.exportBuffer(ids.bsdfLuts, kComputeRead);
    }
}

void Renderer::Impl::declareResolve() {
    const auto record = [this](rg::PassContext& c) {
        const bool lit = !ids.signals[4].isValid();
        c.commands().bindPipeline(pipelines.resolve);
        c.commands().pushConstants(gpu::ResolveParams{
            .frame = frameAddress,
            .visibility = storageSlot(c, ids.visibility),
            .gbuffer = gbufferSlots(c),
            .signals = signalSlots(c),
            .motion = storageSlot(c, ids.motion),
            .reactive = storageSlot(c, ids.reactive),
            .feedback = lit ? 0 : textureFeedbackAddress(c),
            .textureLod = lit ? -std::log2(static_cast<float>(lightingDivisor)) : 0.0F});
        c.commands().dispatch(groups[0], groups[1], 1);
    };
    // At the same time as the lighting where a grid has its own surfaces already.
    const auto queue =
        lightingDivisor > 1 ? rhi::QueueType::AsyncCompute : rhi::QueueType::Graphics;
    auto pass = ids.signals[4].isValid() ? graph.addPass("resolve", queue, record)
                                         : addLightingPass("resolve_lit", record);
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.bsdfLuts, rg::Access::StorageRead, kCompute);
    pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
    readSky(pass);
    for (rg::TextureId& t : ids.gbuffer) {
        if (t.isValid()) {
            t = pass.write(t, rg::Access::StorageWrite, kCompute);
        }
    }
    for (rg::TextureId& t : ids.signals) {
        if (t.isValid()) {
            t = pass.write(t, rg::Access::StorageWrite, kCompute);
        }
    }
    // Analytic opaque motion and zero background motion; clear reactive for later passes.
    ids.motion = pass.write(ids.motion, rg::Access::StorageWrite, kCompute);
    ids.reactive = pass.write(ids.reactive, rg::Access::StorageWrite, kCompute);
    if (ids.signals[4].isValid()) {
        writeTextureFeedback(pass);
    }
}

#if !defined(KAGAMI_SHIPPING) || !KAGAMI_SHIPPING
void Renderer::Impl::declareSolid(bool entityColor) {
    // KagamiCheckStrip.cmake looks for "kagami_solid_view_pass" to verify shipping builds strip it.
    auto pass = graph.addPass("kagami_solid_view_pass", rhi::QueueType::Graphics,
                              [this, entityColor](rg::PassContext& c) {
                                  c.commands().bindPipeline(pipelines.solid);
                                  c.commands().pushConstants(
                                      gpu::SolidParams{.frame = frameAddress,
                                                       .visibility = storageSlot(c, ids.visibility),
                                                       .position = storageSlot(c, ids.gbuffer[0]),
                                                       .normal = storageSlot(c, ids.gbuffer[1]),
                                                       .albedo = storageSlot(c, ids.gbuffer[3]),
                                                       .emission = storageSlot(c, ids.signals[4]),
                                                       .radiance = storageSlot(c, ids.radiance),
                                                       .entityColor = entityColor ? 1U : 0U});
                                  c.commands().dispatch(groups[0], groups[1], 1);
                              });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
    pass.read(ids.gbuffer[0], rg::Access::StorageRead, kCompute);
    pass.read(ids.gbuffer[1], rg::Access::StorageRead, kCompute);
    pass.read(ids.gbuffer[3], rg::Access::StorageRead, kCompute);
    pass.read(ids.signals[4], rg::Access::StorageRead, kCompute);
    ids.radiance = pass.write(ids.radiance, rg::Access::StorageWrite, kCompute);
}
#endif

void Renderer::Impl::declareLighting(bool reference) {
    declareBsdfLuts();
    if (lightingDivisor == 1) {
        declareResolve(); // Else declareDirectAndIndirect does.
    }
    if (reference) {
        frameTracedRays = true;
        ids.direct =
            createTarget(rhi::Format::Rgba32Float, rhi::TextureUsage::Storage, "reference");
        auto pass =
            graph.addPass("reference_pt", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.reference);
                c.commands().pushConstants(gpu::ReferenceParams{
                    .frame = frameAddress, .radiance = storageSlot(c, ids.direct), .padding = 0});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(ids.bsdfLuts, rg::Access::StorageRead, kCompute);
        pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
        pass.read(ids.tlasTransmissive, rg::Access::AccelerationStructureRead, kCompute);
        readSky(pass);
        ids.direct = pass.write(ids.direct, rg::Access::StorageWrite, kCompute);
        return;
    }
    frameTracedRays = true;
    declareLightingInputs();
    declareDirectAndIndirect();
}

void Renderer::Impl::commitHistories(Accumulation accumulation) {
    const bool temporal = accumulation == Accumulation::Temporal;
    const bool converge = accumulation == Accumulation::Converge;
    const std::uint32_t out = 1 - historyParity;
    history[out].written = history[out].written || !temporal;
    if (temporal) {
        for (HistoryTexture& h : denoiser.at(out)) {
            h.written = h.texture.isValid();
        }
    }
    denoiserValid = temporal;
    if (upscaled) {
        taauHistory[out].written = taauHistory[out].texture.isValid();
        for (HistoryTexture& h : fsr3History.at(out)) {
            h.written = h.texture.isValid();
        }
    }
    taauValid = upscaled;
    if (refracting) {
        translucentHistory[out].written = true;
        translucentInstances[out].written = true;
        translucentAnchors[out].written = true;
        translucentGain.written = true;
    }
    translucentValid = refracting;
    if (toonPass) {
        toonHistory[out].written = true;
    }
    toonValid = toonPass;
    prevJitter = jitter;
    prevInternalExtent = frameExtent;
    prevLightingJitter = lightingJitter;
    prevLightingExtent = otherGrid.extent;
    bsdfLutsWritten = true;
    if (atmosphere.active) {
        atmosphere.lutsWritten = true;
        atmosphere.skyViewWritten = true;
        atmosphere.aerialWritten = true;
        atmosphere.written = atmosphere.frame;
    }
    diHistory[out].written = diHistory[out].written || !converge;
    if (!converge) {
        cacheWritten = true;
        clearCache = false;
        cacheStagedExposure = autoExposure.previousExposure;
    }
    diHistoryValid = !converge;
    diHistoryInstances = instanceCount;
    diHistoryEmitters = emitterTable.key;
    lightingStepped = frameLightingSteps;
    historyLighting = frameLighting;
    historyLightKeys.swap(frameLightKeys);
    historyLights.swap(frameLights);
    lastAccumulation = accumulation;
    menuShown = false;
    ++giPhase;
    historyParity = out;
}

Result<void> Renderer::Impl::prepareLitFrame(const FrameDesc& frame, std::uint32_t slotIndex) {
    if (wasSolid) {
        // Returning from solid view restarts every temporal history (RFC 0006 §3.8).
        denoiserValid = false;
        diHistoryValid = false;
        taauValid = false;
        translucentValid = false;
        toonValid = false;
        clearCache = true;
        fog.historyValid = false;
    }
    if (auto r = ensureRadianceCache(); !r) {
        return r;
    }
    updateExposure(frame, slotIndex);
    updateAcoustics(slotIndex);
    if (frame.resetHistory) {
        diHistoryInstances = 0;
        acoustics.reset();
    }
    beginCompaction();
    return {};
}

void Renderer::Impl::finishRenderedFrame(const FrameDesc& frame, const FrameTarget& target,
                                         std::uint32_t slotIndex, bool solid) {
    releaseUploads(); // resident now; destroy waits for this frame's work
    if (solid) {
        posing.stats = {.dispatches = static_cast<std::uint32_t>(posing.instances.size())};
        slots[slotIndex].cullStatsWritten = true;
        occlusion.cleared = occlusion.cleared || occlusion.active;
        bsdfLutsWritten = true;
        prevJitter = jitter;
        prevInternalExtent = frameExtent;
        if (upscaled) {
            const std::uint32_t out = 1 - historyParity;
            taauHistory[out].written = taauHistory[out].texture.isValid();
            historyParity = out;
        }
        taauValid = upscaled;
        menuShown = false;
        wasSolid = true;
    } else {
        commitBlas();
        commitPoses(slotIndex);
        slots[slotIndex].cullStatsWritten = true;
        occlusion.cleared = occlusion.cleared || occlusion.active;
        commitHistories(frame.accumulation);
        diHistoryFrame = frame.frameIndex;
        commitFog();
        wasSolid = false;
        heldReference.written =
            heldReference.written || (target.scene == SceneMode::RenderAndHold &&
                                      frame.accumulation == Accumulation::Converge);
    }
    lastView = frame.view;
    held.written = held.written || target.scene == SceneMode::RenderAndHold;
    heldRadiance.written = heldRadiance.written || target.scene == SceneMode::RenderAndHold;
    lastUsedSolidView = solid;
    lastBuiltAccelerationStructures = frameBuiltAccelerationStructures;
    lastTracedRays = frameTracedRays;
}

#if !defined(KAGAMI_SHIPPING) || !KAGAMI_SHIPPING
Result<void> Renderer::Impl::drawSolidGraph(const FrameDesc& frame, const FrameTarget& target,
                                            const OutputSetup& output, FrameSlot& slot,
                                            std::uint32_t slotIndex) {
    graph.reset();
    ids = {};
    if (auto r = declareUploads(/*buildBlas=*/false); !r) {
        return r;
    }
    ids.scene = graph.importBuffer(slot.scene, rg::ImportDesc{.name = "scene"});
    if (auto r = declareSkinning(slot, slotIndex, /*refitBlas=*/false); !r) {
        return r;
    }
    declareInstanceCull(slot);
    declareTextureFeedback();
    declareGeometry(has(target.readbacks, Readback::Depth));
    declareCullStats(slot);
    declareBsdfLuts();
    declareResolve();
    declareSolid(frame.view == DebugView::SolidEntity);
    if (auto r = declareTextureFeedbackReadback(slotIndex); !r) {
        return r;
    }
    const bool resetSolidTaau = frame.resetHistory || !wasSolid || frame.view != lastView;
    declareUpscaler(frame.camera, resetSolidTaau, /*solid=*/true);
    if (auto r = declareOutput(frame, target, output); !r) {
        return r;
    }
    if (auto r = executeFrame(target, slotIndex, frame.camera.position); !r) {
        return r;
    }
    if (ids.textureFeedback.isValid()) {
        streaming.feedbackWritten.at(slotIndex) = true;
    }
    return {};
}
#endif

Result<void> Renderer::Impl::renderFrame(const FrameDesc& frame, const FrameTarget& target) {
    const bool solid = isSolidView(frame.view);
#if defined(KAGAMI_SHIPPING) && KAGAMI_SHIPPING
    if (solid) {
        return makeError(ErrorCode::Unsupported, "solid view is not available in shipping builds");
    }
#endif
    const auto output = prepareOutput(frame, target);
    if (!output) {
        return std::unexpected(output.error());
    }
    if (auto ready = waitPipelines(); !ready) {
        return ready;
    }
    const auto slotIndex = static_cast<std::uint32_t>(device->frameIndex() % rhi::kFramesInFlight);
    if (auto r = beginFitScale(frame, target); !r) {
        return r;
    }
    if (auto r = beginUpscaling(frame, target); !r) {
        return r;
    }
    if (!solid) {
        if (auto r = prepareLitFrame(frame, slotIndex); !r) {
            return r;
        }
    }
    if (auto r = beginCullStats(slots[slotIndex]); !r) {
        return r;
    }
    updateStreaming(frame, slotIndex);
    const float previousExposure = autoExposure.previousExposure;
    const std::uint32_t savedFramesSinceReset = framesSinceReset;
    const std::uint32_t savedFramesSinceMoving = framesSinceMoving;
    const std::uint32_t savedColdCacheFrames = coldCacheFrames;
    const std::uint32_t savedCacheFadeFrames = cacheFadeFrames;
    const bool savedClearCache = clearCache;
    const std::uint32_t savedJitterIndex = jitterIndex;
    auto drawn = drawFrame(frame, target, *output, slotIndex);
    std::string overrun;
    while (!drawn && drawn.error().code == ErrorCode::OutOfMemory && lowerFitScale(frame, target)) {
        overrun = std::move(drawn.error().message);
        autoExposure.previousExposure = previousExposure;
        framesSinceReset = savedFramesSinceReset;
        framesSinceMoving = savedFramesSinceMoving;
        coldCacheFrames = savedColdCacheFrames;
        cacheFadeFrames = savedCacheFadeFrames;
        clearCache = savedClearCache;
        jitterIndex = savedJitterIndex;
        if (auto r = beginUpscaling(frame, target); !r) {
            return r;
        }
        drawn = drawFrame(frame, target, *output, slotIndex);
    }
    if (!drawn) {
        return makeError(drawn.error().code,
                         std::format("frame {}x{} (internal {}x{}): {}", nativeExtent.width,
                                     nativeExtent.height, allocExtent.width, allocExtent.height,
                                     drawn.error().message));
    }
    const bool found = finishFitSearch(frame, target, overrun.empty());
    if (!overrun.empty() || (found && upscaled)) {
        logInfo("{}x{} renders at {}x{}: {}", nativeExtent.width, nativeExtent.height,
                allocExtent.width, allocExtent.height,
                overrun.empty() ? "estimated from the last extent's targets" : overrun);
    }
    finishRenderedFrame(frame, target, slotIndex, solid);
    return {};
}

void Renderer::Impl::trackLighting(const EnvironmentDesc& environment) {
    frameLighting = lightingKey(frameLightKeys, environment);
    const bool same = frameLighting == historyLighting;
    // The keys of the previous lights with this environment: whether that is the same.
    const bool sameSky = lightingKey(historyLightKeys, environment) == historyLighting;
    const bool glides = same || (sameSky && lightsGlide(historyLights, frameLights));
    // Light that glides follows by the marks of what it reaches (dn_dynamic) and by the shorter
    // memory of the cache (kCacheFadeKept). Starting over shook everything else in view. So does a
    // lamp among many that steps: only what it lights starts over (kFrameLampsSwitched).
    const bool among = !glides && sameSky && emitterTable.changedShare < kLampAmongMany &&
                       lightsGlide(directionalOf(historyLights), directionalOf(frameLights));
    const bool lampSteps = std::exchange(lampStepped, among);
    lampsSwitch = emitterTable.powerSwitched || (among && !lampSteps);
    dynamicLighting |= !same || lampsSwitch;
    frameLightingSteps = !glides && !among;
}

Result<void> Renderer::Impl::drawFrame(const FrameDesc& frame, const FrameTarget& target,
                                       const OutputSetup& output, std::uint32_t slotIndex) {
    frameBuiltAccelerationStructures = false;
    frameTracedRays = false;
    FrameSlot& slot = slots[slotIndex];
    auto written = writeScene(frame, frameExtent, slotIndex).and_then([&] {
        return prepareFrameHistories(frame);
    });
    if (!written) {
        return written;
    }
#if !defined(KAGAMI_SHIPPING) || !KAGAMI_SHIPPING
    if (isSolidView(frame.view)) {
        return drawSolidGraph(frame, target, output, slot, slotIndex);
    }
#endif
    const bool temporal = frame.accumulation == Accumulation::Temporal;
    const bool converge = frame.accumulation == Accumulation::Converge;
    clearCache = clearCache || frame.resetHistory || frameLightingSteps;
    const bool reuseLighting =
        diHistoryValid && !frame.resetHistory && frameLighting == historyLighting;
    // The shader flags are 32-bit integers.
    diSpatial = static_cast<std::uint32_t>(emitterTable.effectiveCount > kDiReuseEmitters);
    diTemporal = reuseLighting && emitterTable.key == diHistoryEmitters ? diSpatial : 0;
    giRate = frame.giRate;
    // Restart both filters on a discrete lighting step (D-b). Keeping TAAU's old output
    // reintroduces the lag even if the denoiser restarts. Preserve both for animated lights.
    const bool resetFilters = frame.resetHistory || (frameLightingSteps && !lightingStepped);

    graph.reset();
    ids = {};
    auto prepared = declareUploads(/*buildBlas=*/true).and_then([&] {
        ids.scene = graph.importBuffer(slot.scene, rg::ImportDesc{.name = "scene"});
        return declareSkinning(slot, slotIndex, /*refitBlas=*/true);
    });
    if (!prepared) {
        return prepared;
    }
    declareInstanceCull(slot);
    declareTextureFeedback();
    declareGeometry(has(target.readbacks, Readback::Depth));
    declareCullStats(slot);
    // After the passes that do without it: they go to the GPU first, and overlap its build.
    declareTlas(slot);
    if (auto r = declareAcoustics(frame, slotIndex); !r) {
        return r;
    }
    declareSky();
    dynamicAgeValid = false;
    const bool resetDenoiser = resetFilters || !denoiserValid || !diHistoryValid;
    framesSinceReset =
        temporal && resetDenoiser ? 0 : std::min(framesSinceReset + 1, kDenoiserWarmFrames);
    if (temporal) {
        importDenoiser();
    }
    declareLighting(converge); // declareIndirectLighting declares the fog passes.
    declareToon(frame, temporal ? resetDenoiser : resetFilters);
    if (temporal) {
        declareDenoiser(resetDenoiser);
    } else {
        declareAccumulation(frame);
    }
    declareTranslucent(frame.resetHistory);
    if (!converge) {
        finishRadianceCache();
    }
    if (auto r = declareTextureFeedbackReadback(slotIndex); !r) {
        return r;
    }
    declareUpscaler(frame.camera, resetFilters);
    if (temporal) {
        declareFrameGeneration(frame, target);
    }
    declareDof(frame.camera);
    declareMotionBlur(frame.camera);
    declarePost(frame);
    declareExposure(frame, slotIndex);
    if (auto r = declareOutput(frame, target, output); !r) {
        return r;
    }
    finishSky();
    finishFog();
    if (auto r = executeFrame(target, slotIndex, frame.camera.position); !r) {
        return r;
    }
    // A declared pass does not write anything when the frame fails before submission.
    if (ids.textureFeedback.isValid()) {
        streaming.feedbackWritten.at(slotIndex) = true;
    }
    if (ids.exposureHistogram.isValid()) {
        autoExposure.written[slotIndex] = autoExposure.generation;
    }
    if (ids.acousticSamples.isValid()) {
        auto& traced = acoustics.slots.at(slotIndex);
        traced.generation = acoustics.generation;
        traced.frame = device->frameIndex();
        acoustics.pathsGeneration = acoustics.generation;
        acoustics.pathsOrigin = frame.camera.position;
    }
    return {};
}

} // namespace kagami::renderer

// SPDX-License-Identifier: Apache-2.0
// Frame declaration (docs/prototype.md §3.2): TLAS build, VisBuffer, resolve, direct and
// indirect lighting (or, in Converge mode, the reference path tracer of docs/rendering.md §3.3),
// DRT, encode, pick and readbacks. Accumulation is in accumulation.cpp and the history
// allocation in resources.cpp. Every resource transition is derived by the render graph
// (Charter §8).

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
constexpr rhi::TextureUsage kReadable = rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc;

[[nodiscard]] rhi::Format displayFormat(rhi::DisplayEncoding encoding) {
    switch (encoding) {
    case rhi::DisplayEncoding::Sdr:
        return rhi::Format::Rgba8Unorm;
    case rhi::DisplayEncoding::Hdr10:
        return rhi::Format::A2b10g10r10Unorm;
    case rhi::DisplayEncoding::Scrgb:
        return rhi::Format::Rgba16Float;
    }
    return rhi::Format::Undefined;
}

[[nodiscard]] std::uint32_t encodingConstant(rhi::DisplayEncoding encoding) {
    switch (encoding) {
    case rhi::DisplayEncoding::Sdr:
        return gpu::kEncodingSrgb;
    case rhi::DisplayEncoding::Hdr10:
        return gpu::kEncodingPq;
    case rhi::DisplayEncoding::Scrgb:
        return gpu::kEncodingScrgb;
    }
    return gpu::kEncodingSrgb;
}

[[nodiscard]] Result<void> validateTarget(const rhi::Device& device, const FrameTarget& target) {
    if (target.extent.width == 0 || target.extent.height == 0) {
        return makeError(ErrorCode::InvalidArgument, "frame target has a zero extent");
    }
    if (!target.swapchain.isValid()) {
        return {};
    }
    if (!device.swapchainInfo(target.swapchain).storageUsage) {
        return makeError(ErrorCode::Unsupported, "swapchain images lack storage usage");
    }
    if (has(target.readbacks, Readback::Display)) {
        return makeError(ErrorCode::InvalidArgument, "display readback needs an offscreen target");
    }
    return {};
}

/// The target's display transform, or an error if its encoding cannot carry it (§10.3).
[[nodiscard]] Result<DisplayTransform> displayTransform(const FrameTarget& target) {
    const bool sdr = target.encoding == rhi::DisplayEncoding::Sdr;
    const DisplayTransform transform = target.displayTransform.value_or(
        drtPreset(sdr ? DrtPreset::Sdr : DrtPreset::Hdr1000Rec2020, DrtLook::Aces, 0.0, {}));
    if (sdr && (transform.peakNits != 100.0F || transform.limiting != color::kRec709)) {
        return makeError(ErrorCode::InvalidArgument,
                         "SDR output takes only the 100 cd/m2 Rec.709 display transform");
    }
    // AgX-HDR keeps 203 cd/m2 paper white; ACES 2.0 is parameterized up to 10000 cd/m2.
    if (!sdr && (std::isnan(transform.peakNits) || transform.peakNits < 203.0F ||
                 transform.peakNits > 10000.0F)) {
        return makeError(ErrorCode::InvalidArgument, "HDR display peak outside [203, 10000] cd/m2");
    }
    return transform;
}

} // namespace

gpu::SignalSlots Renderer::Impl::signalSlots(const rg::PassContext& context) const {
    return {storageSlot(context, ids.signals[0]), storageSlot(context, ids.signals[1]),
            storageSlot(context, ids.signals[2]), storageSlot(context, ids.signals[3]),
            storageSlot(context, ids.signals[4])};
}

void Renderer::Impl::addToSignals(rg::PassBuilder& pass) {
    pass.read(ids.signals[2], rg::Access::StorageRead, kCompute);
    pass.read(ids.signals[3], rg::Access::StorageRead, kCompute);
    ids.signals[0] = pass.write(ids.signals[0], rg::Access::StorageWrite, kCompute);
    ids.signals[1] = pass.write(ids.signals[1], rg::Access::StorageWrite, kCompute);
    // Emission w: rays that met a moving instance mark the pixel (markDynamic, signals.slang).
    ids.signals[4] = pass.write(ids.signals[4], rg::Access::StorageWrite, kCompute);
}

gpu::GBufferSlots Renderer::Impl::gbufferSlots(const rg::PassContext& context) const {
    return {storageSlot(context, ids.gbuffer[0]), storageSlot(context, ids.gbuffer[1]),
            storageSlot(context, ids.gbuffer[2]), storageSlot(context, ids.gbuffer[3]),
            storageSlot(context, ids.gbuffer[4]), storageSlot(context, ids.visibility)};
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

void Renderer::Impl::declareTlas(std::span<const rg::AccelerationStructureId> blas,
                                 const FrameSlot& slot) {
    // docs/prototype.md §5.4: instances go up on the logical transfer queue and the TLAS is
    // rebuilt on async compute; the graph derives ownership transfers and cross-queue waits.
    ids.scene = graph.importBuffer(slot.scene, rg::ImportDesc{.name = "scene"});
    const std::uint64_t instanceBytes =
        std::uint64_t{std::max(instanceCount, 1U)} * sizeof(rhi::AccelerationStructureInstance);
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
                                   instanceCount, rhi::BuildMode::Build, c.buffer(ids.tlasScratch),
                                   0);
            c.commands().buildTlas(
                c.accelerationStructure(ids.tlasTransmissive), c.buffer(ids.instances),
                std::uint64_t{instanceCount - transmissiveInstances} *
                    sizeof(rhi::AccelerationStructureInstance),
                transmissiveInstances, rhi::BuildMode::Build, c.buffer(transmissiveScratch), 0);
        });
    for (const rg::AccelerationStructureId id : blas) {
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
    ids.reactive = createTarget(rhi::Format::R8Unorm, U::ColorAttachment | U::Storage, "reactive");
    // Sampled: fog_tiles reads it (docs/rendering.md §4.5).
    // Readback::Denoiser copies the signals and the position and normal G-buffers (readback.cpp).
    const rhi::TextureUsage dn = has(frameReadbacks, Readback::Denoiser) ? kReadable : U::Storage;
    const rhi::TextureUsage depthUsage = readbackDepth
                                             ? (U::DepthAttachment | U::Sampled | U::TransferSrc)
                                             : (U::DepthAttachment | U::Sampled);
    ids.depth = createTarget(rhi::Format::D32Float, depthUsage, "depth");
    ids.gbuffer = {createTarget(rhi::Format::Rgba32Float, dn, "gbuffer_position"),
                   createTarget(rhi::Format::Rgba16Float, dn | U::Sampled, "gbuffer_normal"),
                   createTarget(rhi::Format::Rgba16Float, U::Storage, "gbuffer_geometric"),
                   createTarget(rhi::Format::Rgba16Float, U::Storage, "gbuffer_albedo"),
                   createTarget(rhi::Format::R16Float, U::Storage, "gbuffer_lod_offset")};
    ids.signals = {createTarget(rhi::Format::Rgba16Float, dn, "diff_radiance"),
                   createTarget(rhi::Format::Rgba16Float, dn, "spec_radiance"),
                   createTarget(rhi::Format::Rgba16Float, dn | U::Sampled, "diff_albedo"),
                   createTarget(rhi::Format::Rgba16Float, dn | U::Sampled, "spec_albedo"),
                   createTarget(rhi::Format::Rgba16Float, dn, "emission")};
    ids.radiance = createTarget(rhi::Format::Rgba32Float, kReadable, "radiance");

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
        const std::array colors{
            rhi::ColorAttachment{.texture = c.texture(ids.visibility),
                                 .load = load,
                                 .clearColor = {invalid, invalid, 0.0F, 0.0F}},
            rhi::ColorAttachment{.texture = c.texture(ids.motion), .load = load},
            rhi::ColorAttachment{.texture = c.texture(ids.reactive), .load = load}};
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
    ids.motion = pass.write(ids.motion, rg::Access::ColorAttachmentWrite);
    ids.reactive = pass.write(ids.reactive, rg::Access::ColorAttachmentWrite);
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

void Renderer::Impl::declareLighting(bool reference) {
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
    }
    {
        auto pass = graph.addPass("resolve", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.resolve);
            c.commands().pushConstants(
                gpu::ResolveParams{.frame = frameAddress,
                                   .visibility = storageSlot(c, ids.visibility),
                                   .gbuffer = gbufferSlots(c),
                                   .signals = signalSlots(c),
                                   .motion = storageSlot(c, ids.motion)});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
        readSky(pass);
        for (rg::TextureId& t : ids.gbuffer) {
            t = pass.write(t, rg::Access::StorageWrite, kCompute);
        }
        for (rg::TextureId& t : ids.signals) {
            t = pass.write(t, rg::Access::StorageWrite, kCompute);
        }
        // Rewrites the rasterized motion of covered pixels (docs/rendering.md §7.1).
        ids.motion = pass.write(ids.motion, rg::Access::StorageWrite, kCompute);
    }
    if (reference) {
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
    declareDirectLighting();
    declareIndirectLighting();
}

Result<Renderer::Impl::OutputSetup> Renderer::Impl::prepareOutput(const FrameDesc& frame,
                                                                  const FrameTarget& target) {
    if (auto valid = validateTarget(*device, target); !valid) {
        return std::unexpected(valid.error());
    }
    frameReadbacks = target.readbacks;
    if (auto r = prepareReadbacks(frame, target.extent); !r) {
        return std::unexpected(r.error());
    }
    const auto transform = displayTransform(target);
    if (!transform) {
        return std::unexpected(transform.error());
    }
    const auto params = acesParams(*transform, target.encoding != rhi::DisplayEncoding::Sdr);
    if (!params) {
        return std::unexpected(params.error());
    }
    return OutputSetup{.transform = *transform, .acesAddress = *params};
}

void Renderer::Impl::declareOutput(const FrameDesc& frame, const FrameTarget& target,
                                   const OutputSetup& output) {
    view = frame.view == DebugView::InstanceIds ? gpu::kViewInstanceIds : gpu::kViewLit;
    ids.hudless =
        createNativeTarget(rhi::Format::Rgba16Float, rhi::TextureUsage::Storage, "hudless");
    {
        const float tanHalfY = std::tan(0.5F * frame.camera.verticalFov);
        const float aspect =
            static_cast<float>(nativeExtent.width) / static_cast<float>(nativeExtent.height);
        const gpu::DrtParams params{.frame = 0,
                                    .aces = output.acesAddress,
                                    .radiance = 0,
                                    .visibility = 0,
                                    .hudless = 0,
                                    .view = view,
                                    .look = output.transform.look == DrtLook::Agx ? gpu::kLookAgx
                                                                                  : gpu::kLookAces,
                                    .vignette = frame.vignette,
                                    .tanHalfFov = {tanHalfY * aspect, tanHalfY}};
        auto pass =
            graph.addPass("drt", rhi::QueueType::Graphics, [this, params](rg::PassContext& c) {
                gpu::DrtParams p = params;
                p.frame = frameAddress;
                p.radiance = storageSlot(c, ids.output);
                p.visibility = storageSlot(c, ids.visibility);
                p.hudless = storageSlot(c, ids.hudless);
                c.commands().bindPipeline(pipelines.drt);
                c.commands().pushConstants(p);
                c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
            });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(ids.output, rg::Access::StorageRead, kCompute);
        pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
        ids.hudless = pass.write(ids.hudless, rg::Access::StorageWrite, kCompute);
    }
    const bool toSwapchain = target.swapchain.isValid();
    ids.target = toSwapchain
                     ? graph.importSwapchainImage(target.swapchain, target.swapchainImage)
                     : createNativeTarget(displayFormat(target.encoding), kReadable, "display");
    encode = gpu::EncodeParams{.extent = {nativeExtent.width, nativeExtent.height},
                               .hudless = 0,
                               .target = 0,
                               .encoding = encodingConstant(target.encoding),
                               .testPattern = target.testPattern ? 1U : 0U};
    auto pass = graph.addPass("encode", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
        gpu::EncodeParams p = encode;
        p.hudless = storageSlot(c, ids.hudless);
        p.target = storageSlot(c, ids.target);
        c.commands().bindPipeline(pipelines.encode);
        c.commands().pushConstants(p);
        c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
    });
    pass.read(ids.hudless, rg::Access::StorageRead, kCompute);
    ids.target = pass.write(ids.target, rg::Access::StorageWrite, kCompute);
    if (toSwapchain) {
        graph.exportTexture(ids.target, rg::ResourceState{.access = rg::Access::Present});
    } else {
        pass.sideEffect();
    }
}

void Renderer::Impl::commitHistories(Accumulation accumulation) {
    const bool temporal = accumulation == Accumulation::Temporal;
    const bool converge = accumulation == Accumulation::Converge;
    const std::uint32_t out = 1 - historyParity;
    history[out].written = history[out].written || !temporal;
    if (temporal) {
        for (HistoryTexture& h : denoiser.at(out)) {
            h.written = true;
        }
    }
    denoiserValid = temporal;
    if (upscaled) {
        taauHistory[out].written = true;
    }
    taauValid = upscaled;
    if (refracting) {
        translucentHistory[out].written = true;
        translucentInstances[out].written = true;
        translucentAnchors[out].written = true;
        translucentGain.written = true;
    }
    translucentValid = refracting;
    prevJitter = jitter;
    prevInternalExtent = frameExtent;
    bsdfLutsWritten = true;
    if (atmosphere.active) {
        atmosphere.lutsWritten = true;
        atmosphere.skyViewWritten = true;
        atmosphere.aerialWritten = true;
        atmosphere.written = atmosphere.frame;
    }
    diHistory[out].written = diHistory[out].written || !converge;
    giHistory[out].written = giHistory[out].written || !converge;
    cacheWritten = cacheWritten || !converge;
    diHistoryValid = !converge;
    diHistoryRebuilds = emitterTable.rebuilds;
    lightingChanged = frameLighting != historyLighting;
    historyLighting = frameLighting;
    lastAccumulation = accumulation;
    historyGiRate = giRate;
    prevGiPhase = giPhase;
    ++giPhase;
    historyParity = out;
}

Result<void> Renderer::Impl::renderFrame(const FrameDesc& frame, const FrameTarget& target) {
    const auto output = prepareOutput(frame, target);
    if (!output) {
        return std::unexpected(output.error());
    }
    if (auto ready = waitPipelines(); !ready) {
        return ready;
    }
    const auto slotIndex = static_cast<std::uint32_t>(device->frameIndex() % rhi::kFramesInFlight);
    FrameSlot& slot = slots[slotIndex];
    if (auto r = beginUpscaling(frame, target); !r) {
        return r;
    }
    if (auto r = ensureRadianceCache(); !r) {
        return r;
    }
    updateExposure(frame, slotIndex);
    if (auto r = beginCullStats(slot); !r) {
        return r;
    }
    beginCompaction();
    if (auto r = writeScene(frame, frameExtent, slotIndex); !r) {
        return r;
    }
    if (auto result = prepareFrameHistories(frame); !result) {
        return result;
    }
    const bool temporal = frame.accumulation == Accumulation::Temporal;
    const bool converge = frame.accumulation == Accumulation::Converge;
    frameLighting = lightingKey(frame.lights, frame.environment);
    const bool sameLighting = frameLighting == historyLighting;
    clearCache = frame.resetHistory || !sameLighting;
    const bool reuseLighting = diHistoryValid && !clearCache;
    // The shader flags are 32-bit integers.
    diTemporal =
        static_cast<std::uint32_t>(reuseLighting && emitterTable.rebuilds == diHistoryRebuilds);
    // A GI history of another rate holds reservoirs of other cells (§5.2.1).
    giRate = frame.giRate;
    giTemporal = static_cast<std::uint32_t>(reuseLighting && giRate == historyGiRate);
    // Restart both filters on a discrete lighting step (D-b). Keeping TAAU's old output
    // reintroduces the lag even if the denoiser restarts. Preserve both for animated lights.
    const bool lightingStep = !sameLighting && !lightingChanged;
    const bool resetFilters = frame.resetHistory || lightingStep;

    graph.reset();
    ids = {};
    const std::span<const rg::AccelerationStructureId> blas = declareUploads();
    declareTlas(blas, slot);
    declareInstanceCull(slot);
    declareGeometry(has(target.readbacks, Readback::Depth));
    declareCullStats(slot);
    declareSky();
    declareLighting(converge); // declareIndirectLighting declares the fog passes.
    if (temporal) {
        declareDenoiser(resetFilters || !denoiserValid || !diHistoryValid);
        declareRayReconstruction(frame.camera, resetFilters);
    } else {
        declareAccumulation(frame);
    }
    declareTranslucent(frame.resetHistory);
    declareTaau(resetFilters);
    declareDof(frame.camera);
    declareMotionBlur(frame.camera);
    declarePost(frame);
    declareExposure(frame, slotIndex);
    declareOutput(frame, target, *output);
    finishSky();
    finishFog();
    const bool wantsReadback = target.readbacks != Readback::None;
    ReadbackLayout pendingLayout{};
    if (wantsReadback) {
        auto layout = declareReadbacks(target, slot);
        if (!layout) {
            return std::unexpected(layout.error());
        }
        pendingLayout = *layout;
    }
    if (auto r = graph.execute(); !r) {
        rrActive = false;
        return r;
    }

    // Uploads are resident: retire their staging memory (destroy waits for this frame's work).
    for (const PendingBuffer& p : pendingBuffers) {
        device->destroyBuffer(p.staging);
    }
    for (const PendingImage& p : pendingImages) {
        device->destroyBuffer(p.staging);
    }
    pendingBuffers.clear();
    pendingImages.clear();
    // Only submitted builds wrote their compacted-size queries.
    compactQueue.insert(compactQueue.end(),
                        std::next(meshOrder.begin(), static_cast<std::ptrdiff_t>(builtBlas)),
                        meshOrder.end());
    builtBlas = meshOrder.size();
    for (const Compaction& compaction : compactions) {
        device->destroyAccelerationStructure(compaction.source);
    }
    compactions.clear();
    slot.cullStatsWritten = true;
    occlusion.cleared = occlusion.cleared || occlusion.active;
    commitHistories(frame.accumulation);
    commitFog();
    if (wantsReadback) {
        readback.valid = true;
        readback.slot = slotIndex;
        readback.extent = nativeExtent;
        readback.encoding = target.encoding;
        readback.flags = target.readbacks;
        readback.layout = pendingLayout;
        readback.origin = frame.camera.position;
        readback.done = graph.exportSyncPoint(ids.readback);
    }
    return {};
}

} // namespace kagami::renderer

// SPDX-License-Identifier: Apache-2.0
// Frame declaration (docs/prototype.md §3.2): TLAS build, VisBuffer, resolve, direct and
// indirect lighting (or, in Converge mode, the reference path tracer of docs/rendering.md §3.3),
// accumulation, spatial filter, DRT, encode, pick and readbacks. Every resource transition is
// derived by the render graph (Charter §8).

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <functional>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
constexpr rhi::TextureUsage kReadable = rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc;
/// Temporal mode caps the history so lighting changes fade in within ~16 frames.
constexpr std::uint32_t kTemporalMaxSamples = 16;

[[nodiscard]] rhi::Format displayFormat(rhi::DisplayEncoding encoding) {
    switch (encoding) {
    case rhi::DisplayEncoding::Sdr:
        return rhi::Format::Rgba8Unorm;
    case rhi::DisplayEncoding::Hdr10:
        return rhi::Format::A2b10g10r10Unorm;
    }
    return rhi::Format::Undefined;
}

[[nodiscard]] Result<rhi::TextureHandle> createHistory(rhi::Device& device, platform::Extent extent,
                                                       rhi::Format format, std::string_view name) {
    return device.createTexture(rhi::TextureDesc{.width = extent.width,
                                                 .height = extent.height,
                                                 .format = format,
                                                 .usage = rhi::TextureUsage::Storage,
                                                 .category = rhi::MemoryCategory::TransientTargets,
                                                 .debugName = name});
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
}

gpu::GBufferSlots Renderer::Impl::gbufferSlots(const rg::PassContext& context) const {
    return {storageSlot(context, ids.gbuffer[0]), storageSlot(context, ids.gbuffer[1]),
            storageSlot(context, ids.gbuffer[2]), storageSlot(context, ids.gbuffer[3]),
            storageSlot(context, ids.visibility)};
}

Result<void> Renderer::Impl::ensureHistory(platform::Extent extent, bool withDenoiser) {
    if (historyExtent.width != extent.width || historyExtent.height != extent.height) {
        if (auto r = createReservoirHistory(extent); !r) {
            return r;
        }
    }
    if (withDenoiser) {
        return ensureDenoiser(extent);
    }
    if (history[0].texture.isValid()) {
        return {};
    }
    // The Mean and Converge accumulation history exists only once such a frame is rendered.
    for (std::size_t i = 0; i < history.size(); ++i) {
        auto h = createHistory(*device, extent, rhi::Format::Rgba32Float, "history");
        if (!h) {
            return std::unexpected(h.error());
        }
        history[i].texture = *h;
        auto d = createHistory(*device, extent, rhi::Format::R32Float, "history_distance");
        if (!d) {
            return std::unexpected(d.error());
        }
        distance[i].texture = *d;
    }
    return {};
}

Result<void> Renderer::Impl::createReservoirHistory(platform::Extent extent) {
    for (std::size_t i = 0; i < history.size(); ++i) {
        device->destroyTexture(history[i].texture);
        device->destroyTexture(distance[i].texture);
        device->destroyBuffer(diHistory[i].buffer);
        device->destroyBuffer(giHistory[i].buffer);
        history[i] = {};
        distance[i] = {};
        diHistory[i] = {};
        giHistory[i] = {};
    }
    diHistoryValid = false;
    for (std::size_t i = 0; i < history.size(); ++i) {
        auto di = device->createBuffer(rhi::BufferDesc{
            .size = std::uint64_t{extent.width} * extent.height * sizeof(gpu::DiHistory),
            .usage = rhi::BufferUsage::Storage,
            .category = rhi::MemoryCategory::TransientTargets,
            .debugName = "di_history"});
        if (!di) {
            return std::unexpected(di.error());
        }
        diHistory[i].buffer = *di;
        auto gi = device->createBuffer(rhi::BufferDesc{
            .size = std::uint64_t{extent.width} * extent.height * sizeof(gpu::GiReservoir),
            .usage = rhi::BufferUsage::Storage,
            .category = rhi::MemoryCategory::TransientTargets,
            .debugName = "gi_history"});
        if (!gi) {
            return std::unexpected(gi.error());
        }
        giHistory[i].buffer = *gi;
    }
    historyExtent = extent;
    return {};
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
    auto pass =
        graph.addPass("build_tlas", rhi::QueueType::AsyncCompute, [this](rg::PassContext& c) {
            c.commands().buildTlas(c.accelerationStructure(ids.tlas), c.buffer(ids.instances), 0,
                                   instanceCount, rhi::BuildMode::Build, c.buffer(ids.tlasScratch),
                                   0);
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
}

void Renderer::Impl::declareGeometry(bool readbackDepth) {
    using U = rhi::TextureUsage;
    ids.visibility =
        createTarget(rhi::Format::Rg32Uint, U::ColorAttachment | kReadable, "visibility");
    ids.motion = createTarget(rhi::Format::Rg32Float, U::ColorAttachment | kReadable, "motion");
    ids.reactive = createTarget(rhi::Format::R8Unorm, U::ColorAttachment | U::Storage, "reactive");
    const rhi::TextureUsage depthUsage =
        readbackDepth ? (U::DepthAttachment | U::TransferSrc) : U::DepthAttachment;
    ids.depth = createTarget(rhi::Format::D32Float, depthUsage, "depth");
    ids.gbuffer = {createTarget(rhi::Format::Rgba32Float, U::Storage, "gbuffer_position"),
                   createTarget(rhi::Format::Rgba16Float, U::Storage, "gbuffer_normal"),
                   createTarget(rhi::Format::Rgba16Float, U::Storage, "gbuffer_geometric"),
                   createTarget(rhi::Format::Rgba16Float, U::Storage, "gbuffer_albedo")};
    ids.signals = {createTarget(rhi::Format::Rgba16Float, U::Storage, "diff_radiance"),
                   createTarget(rhi::Format::Rgba16Float, U::Storage, "spec_radiance"),
                   createTarget(rhi::Format::Rgba16Float, U::Storage, "diff_albedo"),
                   createTarget(rhi::Format::Rgba16Float, U::Storage, "spec_albedo"),
                   createTarget(rhi::Format::Rgba16Float, U::Storage, "emission")};
    ids.radiance = createTarget(rhi::Format::Rgba32Float, kReadable, "radiance");

    auto pass = graph.addPass("visbuffer", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
        const auto invalid = std::bit_cast<float>(gpu::kInvalidInstance);
        const std::array colors{rhi::ColorAttachment{.texture = c.texture(ids.visibility),
                                                     .clearColor = {invalid, invalid, 0.0F, 0.0F}},
                                rhi::ColorAttachment{.texture = c.texture(ids.motion)},
                                rhi::ColorAttachment{.texture = c.texture(ids.reactive)}};
        const rhi::DepthAttachment depthAttachment{.texture = c.texture(ids.depth)};
        c.commands().beginRendering(rhi::RenderingDesc{.colors = colors,
                                                       .depth = &depthAttachment,
                                                       .width = frameExtent.width,
                                                       .height = frameExtent.height});
        // One draw per non-empty bucket (docs/rendering.md §8.1, §8.2): opaque then alpha
        // cutout, each back-face culled for single-sided and unculled for double-sided
        // instances.
        for (std::size_t bucket = 0; bucket < kVisBuckets; ++bucket) {
            const std::uint32_t first = taskOffsets[bucket];
            const std::uint32_t count = taskOffsets[bucket + 1] - first;
            if (count == 0) {
                continue;
            }
            const bool masked = bucket >= visBucket(true, false);
            const bool doubleSided = (bucket % 2U) != 0U;
            c.commands().bindPipeline(masked ? pipelines.visbufferMasked : pipelines.visbuffer);
            c.commands().setCullMode(doubleSided ? rhi::CullMode::None : rhi::CullMode::Back);
            c.commands().pushConstants(
                gpu::VisBufferParams{.frame = frameAddress, .taskBase = first});
            c.commands().drawMeshTasks(count, 1, 1);
        }
        c.commands().endRendering();
    });
    pass.read(ids.scene, rg::Access::StorageRead,
              rg::ShaderStages::Task | rg::ShaderStages::Mesh | rg::ShaderStages::Fragment);
    ids.visibility = pass.write(ids.visibility, rg::Access::ColorAttachmentWrite);
    ids.motion = pass.write(ids.motion, rg::Access::ColorAttachmentWrite);
    ids.reactive = pass.write(ids.reactive, rg::Access::ColorAttachmentWrite);
    ids.depth = pass.write(ids.depth, rg::Access::DepthAttachmentWrite);
}

void Renderer::Impl::readShading(rg::PassBuilder& pass) const {
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.bsdfLuts, rg::Access::StorageRead, kCompute);
    pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
    for (const rg::TextureId t : ids.gbuffer) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    // loadGBuffer re-evaluates extended materials from the VisBuffer (docs/rendering.md §3.1).
    pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
    readSky(pass);
}

void Renderer::Impl::declareLighting(bool reference, float referenceFogExtinction) {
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
                                   .padding = 0});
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
    }
    if (reference) {
        ids.direct =
            createTarget(rhi::Format::Rgba32Float, rhi::TextureUsage::Storage, "reference");
        auto pass = graph.addPass("reference_pt", rhi::QueueType::Graphics,
                                  [this, referenceFogExtinction](rg::PassContext& c) {
                                      c.commands().bindPipeline(pipelines.reference);
                                      c.commands().pushConstants(gpu::ReferenceParams{
                                          .frame = frameAddress,
                                          .radiance = storageSlot(c, ids.direct),
                                          .fogExtinction = referenceFogExtinction});
                                      c.commands().dispatch(groups[0], groups[1], 1);
                                  });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(ids.bsdfLuts, rg::Access::StorageRead, kCompute);
        pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
        readSky(pass);
        ids.direct = pass.write(ids.direct, rg::Access::StorageWrite, kCompute);
        return;
    }
    declareDirectLighting();
    declareIndirectLighting();
}

void Renderer::Impl::declareAccumulation(const FrameDesc& frame) {
    const auto importHistory = [&](const HistoryTexture& h, std::string_view name) {
        return graph.importTexture(
            h.texture,
            rg::ImportDesc{.state = h.written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    ids.historyIn = importHistory(history[historyParity], "history_in");
    ids.historyOut = importHistory(history[1 - historyParity], "history_out");
    ids.distanceIn = importHistory(distance[historyParity], "distance_in");
    ids.distanceOut = importHistory(distance[1 - historyParity], "distance_out");
    const bool converge = frame.accumulation == Accumulation::Converge;
    const bool temporal = frame.accumulation == Accumulation::Temporal;
    switch (frame.accumulation) {
    case Accumulation::Temporal:
        accumulateMode.mode = gpu::kAccumulateTemporal;
        break;
    case Accumulation::Converge:
        accumulateMode.mode = gpu::kAccumulateConverge;
        break;
    case Accumulation::Mean:
        accumulateMode.mode = gpu::kAccumulateMean;
        break;
    }
    // A mode switch restarts the history (Mean starts its average there), not the reservoirs.
    accumulateMode.reset = frame.resetHistory || !history[historyParity].written ||
                                   frame.accumulation != lastAccumulation ||
                                   frame.referenceFogExtinction != lastReferenceFogExtinction
                               ? 1U
                               : 0U;
    accumulateMode.maxSamples = temporal ? kTemporalMaxSamples : 0xFFFFFFFFU;
    spatialEnabled = temporal ? 1U : 0U;
    {
        auto pass = graph.addPass("accumulate", rhi::QueueType::Graphics,
                                  [this, converge](rg::PassContext& c) {
                                      gpu::AccumulateParams p = accumulateMode;
                                      p.frame = frameAddress;
                                      p.gbuffer = gbufferSlots(c);
                                      p.signals = signalSlots(c);
                                      p.reference = converge ? storageSlot(c, ids.direct) : 0;
                                      p.motion = storageSlot(c, ids.motion);
                                      p.historyIn = storageSlot(c, ids.historyIn);
                                      p.historyOut = storageSlot(c, ids.historyOut);
                                      p.distanceIn = storageSlot(c, ids.distanceIn);
                                      p.distanceOut = storageSlot(c, ids.distanceOut);
                                      c.commands().bindPipeline(pipelines.accumulate);
                                      c.commands().pushConstants(p);
                                      c.commands().dispatch(groups[0], groups[1], 1);
                                  });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        for (const rg::TextureId t : ids.gbuffer) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
        for (const rg::TextureId t : {ids.motion, ids.historyIn, ids.distanceIn}) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
        if (converge) {
            pass.read(ids.direct, rg::Access::StorageRead, kCompute);
        } else {
            for (const rg::TextureId t : ids.signals) {
                pass.read(t, rg::Access::StorageRead, kCompute);
            }
        }
        ids.historyOut = pass.write(ids.historyOut, rg::Access::StorageWrite, kCompute);
        ids.distanceOut = pass.write(ids.distanceOut, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass("spatial", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.spatial);
            c.commands().pushConstants(gpu::SpatialParams{.frame = frameAddress,
                                                          .gbuffer = gbufferSlots(c),
                                                          .history = storageSlot(c, ids.historyOut),
                                                          .output = storageSlot(c, ids.radiance),
                                                          .enabled = spatialEnabled});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        for (const rg::TextureId t : ids.gbuffer) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
        pass.read(ids.historyOut, rg::Access::StorageRead, kCompute);
        readSky(pass);
        ids.radiance = pass.write(ids.radiance, rg::Access::StorageWrite, kCompute);
    }
    for (const rg::TextureId t : {ids.historyIn, ids.historyOut, ids.distanceIn, ids.distanceOut}) {
        graph.exportTexture(t, kComputeRead);
    }
}

void Renderer::Impl::declareOutput(const FrameDesc& frame, const FrameTarget& target) {
    const bool hdr = target.encoding == rhi::DisplayEncoding::Hdr10;
    view = frame.view == DebugView::InstanceIds ? gpu::kViewInstanceIds : gpu::kViewLit;
    ids.hudless =
        createNativeTarget(rhi::Format::Rgba16Float, rhi::TextureUsage::Storage, "hudless");
    {
        const std::uint64_t acesAddress = device->bufferAddress(aces[hdr ? 1 : 0]);
        auto pass =
            graph.addPass("drt", rhi::QueueType::Graphics, [this, acesAddress](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.drt);
                c.commands().pushConstants(
                    gpu::DrtParams{.frame = frameAddress,
                                   .aces = acesAddress,
                                   .radiance = storageSlot(c, ids.output),
                                   .visibility = storageSlot(c, ids.visibility),
                                   .hudless = storageSlot(c, ids.hudless),
                                   .view = view});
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
                               .encoding = hdr ? gpu::kEncodingPq : gpu::kEncodingSrgb,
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
    distance[out].written = distance[out].written || !temporal;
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
    }
    diHistory[out].written = diHistory[out].written || !converge;
    giHistory[out].written = giHistory[out].written || !converge;
    cacheWritten = cacheWritten || !converge;
    diHistoryValid = !converge;
    diHistoryRebuilds = emitterTable.rebuilds;
    lightingChanged = frameLighting != historyLighting;
    historyLighting = frameLighting;
    lastAccumulation = accumulation;
    historyParity = out;
}

Result<void> Renderer::Impl::renderFrame(const FrameDesc& frame, const FrameTarget& target) {
    if (!std::isfinite(frame.referenceFogExtinction) || frame.referenceFogExtinction < 0.0F ||
        (frame.referenceFogExtinction > 0.0F && frame.accumulation != Accumulation::Converge)) {
        return makeError(ErrorCode::InvalidArgument,
                         "reference fog requires finite nonnegative extinction and Converge mode");
    }
    if (auto valid = validateTarget(*device, target); !valid) {
        return valid;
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
    if (auto r = writeScene(frame, frameExtent, slotIndex); !r) {
        return r;
    }
    const bool temporal = frame.accumulation == Accumulation::Temporal;
    if (auto r = ensureHistory(allocExtent, temporal); !r) {
        return r;
    }
    refracting = std::ranges::any_of(translucentDraws, std::not_fn(&TranslucentDraw::blend));
    if (refracting) {
        if (auto r = ensureTranslucentHistory(allocExtent); !r) {
            return r;
        }
    }

    const bool converge = frame.accumulation == Accumulation::Converge;
    frameLighting = lightingKey(frame.lights, frame.environment);
    const bool sameLighting = frameLighting == historyLighting;
    diTemporal = diHistoryValid && !frame.resetHistory && sameLighting &&
                         emitterTable.rebuilds == diHistoryRebuilds
                     ? 1U
                     : 0U;
    giTemporal = diHistoryValid && !frame.resetHistory && sameLighting ? 1U : 0U;
    clearCache = frame.resetHistory || !sameLighting;

    graph.reset();
    ids = {};
    const std::vector<rg::AccelerationStructureId> blas = declareUploads();
    declareTlas(blas, slot);
    declareGeometry(has(target.readbacks, Readback::Depth));
    declareSky();
    declareLighting(converge, frame.referenceFogExtinction);
    if (temporal) {
        declareDenoiser(frame.resetHistory || !denoiserValid || !diHistoryValid);
    } else {
        declareAccumulation(frame);
    }
    declareTranslucent(frame.resetHistory);
    declareTaau(frame.resetHistory);
    declareOutput(frame, target);
    finishSky();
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
    pendingBlas.clear();
    commitHistories(frame.accumulation);
    lastReferenceFogExtinction = frame.referenceFogExtinction;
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

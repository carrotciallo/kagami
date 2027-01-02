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
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
constexpr rhi::TextureUsage kReadable = rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc;

/// A lamp with less than this share of the power of all lamps is one among many.
constexpr double kLampAmongMany = 0.5;

[[nodiscard]] std::vector<LightDesc> directionalOf(std::span<const LightDesc> lights) {
    std::vector<LightDesc> result;
    std::ranges::copy_if(lights, std::back_inserter(result),
                         [](const LightDesc& l) { return l.type == LightType::Directional; });
    return result;
}

/// Share in [0, 1] reflecting how fast directional lights changed between `before` and `now`.
/// Slow sunrise/sunset glides return ~0.04-0.08 so the radiance cache and steady filter stay calm
/// instead of collapsing to 2-4 frames; fast motion or discrete steps return up to 1.0.
[[nodiscard]] double directionalMoveShare(std::span<const LightDesc> before,
                                          std::span<const LightDesc> now) {
    if (before.size() != now.size()) {
        return 1.0;
    }
    double totalI = 0.0;
    for (std::size_t i = 0; i < now.size(); ++i) {
        if (before[i].type == LightType::Directional || now[i].type == LightType::Directional) {
            totalI += std::max(double{before[i].intensity}, double{now[i].intensity});
        }
    }
    double worst = 0.0;
    for (std::size_t i = 0; i < now.size(); ++i) {
        const LightDesc& a = before[i];
        const LightDesc& b = now[i];
        if (a.type != LightType::Directional && b.type != LightType::Directional) {
            continue;
        }
        if (a.type != b.type) {
            return 1.0;
        }
        const Vec3 da = rotate(a.placement.rotation, {0, 0, -1});
        const Vec3 db = rotate(b.placement.rotation, {0, 0, -1});
        const double angle = std::acos(std::clamp(static_cast<double>(dot(da, db)), -1.0, 1.0));
        // Weight intensity changes against total directional illuminance so a tiny fading moon
        // next to a 100,000-lux sun never triggers a full-scene cache/history collapse.
        const double shareI =
            totalI > 0.0 ? std::max(double{a.intensity}, double{b.intensity}) / totalI : 0.0;
        const double relI =
            totalI > 0.0 ? std::abs(double{b.intensity} - double{a.intensity}) / totalI : 0.0;
        if ((angle > 1e-6 && shareI > 1e-3) || relI > 1e-5) {
            const double rate = std::max((angle / 0.035) * shareI, relI * 0.5);
            worst = std::max(worst, std::clamp(rate, 0.12, 0.24));
        }
    }
    return worst;
}

} // namespace

gpu::SignalSlots Renderer::Impl::signalSlots(const rg::PassContext& context) const {
    return {.specular = storageSlot(context, ids.signals.specular),
            .diffuseAlbedo = storageSlot(context, ids.signals.diffuseAlbedo),
            .specularAlbedo = storageSlot(context, ids.signals.specularAlbedo),
            .emission = storageSlot(context, ids.signals.emission),
            .direct = storageSlot(context, ids.signals.direct)};
}

void Renderer::Impl::readAlbedos(rg::PassBuilder& pass) const {
    pass.read(ids.signals.diffuseAlbedo, rg::Access::StorageRead, kCompute);
    pass.read(ids.signals.specularAlbedo, rg::Access::StorageRead, kCompute);
}

gpu::GBufferSlots Renderer::Impl::gbufferSlots(const rg::PassContext& context) const {
    return {storageSlot(context, ids.gbuffer[0]), storageSlot(context, ids.gbuffer[1]),
            storageSlot(context, ids.gbuffer[2]), storageSlot(context, ids.gbuffer[3]),
            storageSlot(context, ids.gbuffer[4]), storageSlot(context, ids.visibility),
            storageSlot(context, ids.gbuffer[5])};
}

rg::TextureId Renderer::Impl::createTarget(rhi::Format format, rhi::TextureUsage usage,
                                           std::string_view name, bool concurrent) {
    return graph.createTexture(rhi::TextureDesc{.width = allocExtent.width,
                                                .height = allocExtent.height,
                                                .format = format,
                                                .usage = usage,
                                                .category = rhi::MemoryCategory::TransientTargets,
                                                .debugName = name,
                                                .concurrent = concurrent});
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

void Renderer::Impl::declareGeometry(Readback readbacks) {
    using U = rhi::TextureUsage;
    ids.visibility =
        createTarget(rhi::Format::Rg32Uint, U::ColorAttachment | kReadable, "visibility");
    ids.motion = createTarget(rhi::Format::Rgba32Float, kReadable | U::Sampled, "motion");
    ids.reactive = createTarget(rhi::Format::R8Unorm, U::ColorAttachment | U::Storage | U::Sampled,
                                "reactive");
    // Sampled: fog_tiles reads it (docs/rendering.md §4.5).
    const rhi::TextureUsage depthUsage = has(readbacks, Readback::Depth)
                                             ? (U::DepthAttachment | U::Sampled | U::TransferSrc)
                                             : (U::DepthAttachment | U::Sampled);
    ids.depth = createTarget(rhi::Format::D32Float, depthUsage, "depth");
    const auto target = [&](rhi::Format format, std::string_view name) {
        return createTarget(format, U::Storage, name);
    };
    // Sampled: the networks read them.
    const auto guide = [&](std::string_view name) {
        return createTarget(rhi::Format::Rgba16Float, U::Storage | U::Sampled, name);
    };
    ids.gbuffer = {target(rhi::Format::Rgba32Float, "gbuffer_position"),
                   createTarget(rhi::Format::Rgba16Float,
                                U::Storage | U::Sampled |
                                    (has(readbacks, Readback::Normal) ? U::TransferSrc : U::None),
                                "gbuffer_normal"),
                   target(rhi::Format::Rgba16Float, "gbuffer_geometric"),
                   target(rhi::Format::Rgba16Float, "gbuffer_albedo"),
                   target(rhi::Format::R16Float, "gbuffer_lod_offset"),
                   target(rhi::Format::Rgba32Uint, "gbuffer_mirror")};
    ids.signals = {.specular = target(rhi::Format::Rgba16Float, "spec_radiance"),
                   .diffuseAlbedo = guide("diff_albedo"),
                   .specularAlbedo = guide("spec_albedo"),
                   .emission = target(rhi::Format::Rgba16Float, "emission"),
                   .direct = target(rhi::Format::Rgba16Float, "direct_radiance")};
    ids.radiance = createTarget(rhi::Format::Rgba32Float, kReadable, "radiance");

    if (nativeSurfaces) {
        ids.native.visibility = createNativeTarget(
            rhi::Format::Rg32Uint, U::ColorAttachment | U::Storage, "native_visibility");
        ids.native.depth = createNativeTarget(rhi::Format::D32Float,
                                              U::DepthAttachment | U::Sampled, "native_depth");
    }
    declareVisBuffer("visbuffer", geometryTarget(), true, false);
    if (occlusion.active) {
        declareOcclusionPhase2();
    }
    if (nativeSurfaces) {
        declareVisBuffer("visbuffer_light",
                         {.visibility = &ids.visibility,
                          .depth = &ids.depth,
                          .frame = frameAddress,
                          .extent = frameExtent},
                         true, occlusion.active);
    }
}

Renderer::Impl::VisTarget Renderer::Impl::geometryTarget() {
    return {.visibility = nativeSurfaces ? &ids.native.visibility : &ids.visibility,
            .depth = nativeSurfaces ? &ids.native.depth : &ids.depth,
            .frame = geometryAddress(),
            .extent = geometryExtent()};
}

void Renderer::Impl::declareVisBuffer(std::string_view name, const VisTarget& target, bool early,
                                      bool late) {
    auto pass = graph.addPass(
        name, rhi::QueueType::Graphics,
        [this, visibility = *target.visibility, depth = *target.depth, frame = target.frame,
         extent = target.extent, early, late](rg::PassContext& c) {
            // Phase 2 of the occlusion cull adds to phase 1's targets (docs/geometry.md §4.2).
            const rhi::LoadOp load = early ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
            const auto invalid = std::bit_cast<float>(gpu::kInvalidInstance);
            const std::array colors{
                rhi::ColorAttachment{.texture = c.texture(visibility),
                                     .load = load,
                                     .clearColor = {invalid, invalid, 0.0F, 0.0F}}};
            const rhi::DepthAttachment depthAttachment{.texture = c.texture(depth), .load = load};
            c.commands().beginRendering(rhi::RenderingDesc{.colors = colors,
                                                           .depth = &depthAttachment,
                                                           .width = extent.width,
                                                           .height = extent.height});
            // Draws by bucket (docs/rendering.md §8.1, §8.2): opaque then alpha cutout, each
            // back-face culled for single-sided and unculled for double-sided instances.
            // meshlet_cull fills the list of each bucket (cull.cpp); empty buckets have no draws.
            for (std::size_t i = 0; i < visDraws.size(); ++i) {
                const VisDraw& draw = visDraws[i];
                if (draw.list.slot != i) {
                    continue; // Listed with the first chunk of its bucket.
                }
                const bool masked = draw.bucket >= visBucket(true, false);
                const bool doubleSided = (draw.bucket % 2U) != 0U;
                c.commands().bindPipeline(masked ? pipelines.visbufferMasked : pipelines.visbuffer);
                c.commands().setCullMode(doubleSided ? rhi::CullMode::None : rhi::CullMode::Back);
                if (early) {
                    drawMeshlets(c, visList(draw, false), frame);
                }
                if (late) {
                    drawMeshlets(c, visList(draw, true), frame);
                }
            }
            c.commands().endRendering();
        });
    pass.read(ids.scene, rg::Access::StorageRead,
              rg::ShaderStages::Mesh | rg::ShaderStages::Fragment);
    readCull(pass);
    *target.visibility = pass.write(*target.visibility, rg::Access::ColorAttachmentWrite);
    *target.depth = pass.write(*target.depth, rg::Access::DepthAttachmentWrite);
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

gpu::ResolveParams Renderer::Impl::resolveParams(const rg::PassContext& c) const {
    return {.frame = frameAddress,
            .visibility = storageSlot(c, ids.visibility),
            .gbuffer = gbufferSlots(c),
            .signals = signalSlots(c),
            .motion = storageSlot(c, ids.motion),
            .reactive = storageSlot(c, ids.reactive),
            .feedback = textureFeedbackAddress(c),
            // The jittered samples of several frames hold the detail of the native pixels.
            .textureLod = std::log2(static_cast<float>(frameExtent.width) /
                                    static_cast<float>(nativeExtent.width))};
}

void Renderer::Impl::declareResolve() {
    auto pass = graph.addPass("resolve", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
        c.commands().bindPipeline(pipelines.resolve);
        c.commands().pushConstants(resolveParams(c));
        c.commands().dispatch(groups[0], groups[1], 1);
    });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.bsdfLuts, rg::Access::StorageRead, kCompute);
    pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
    readSky(pass);
    for (rg::TextureId& t : ids.gbuffer) {
        t = pass.write(t, rg::Access::StorageWrite, kCompute);
    }
    auto& signals = ids.signals;
    for (rg::TextureId* t : {&signals.specular, &signals.diffuseAlbedo, &signals.specularAlbedo,
                             &signals.emission, &signals.direct}) {
        *t = pass.write(*t, rg::Access::StorageWrite, kCompute);
    }
    // Analytic opaque motion and zero background motion; clear reactive for later passes.
    ids.motion = pass.write(ids.motion, rg::Access::StorageWrite, kCompute);
    ids.reactive = pass.write(ids.reactive, rg::Access::StorageWrite, kCompute);
    writeTextureFeedback(pass);
}

void Renderer::Impl::declareMirrors() {
    auto pass =
        graph.addPass("resolve_mirrors", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.resolveMirrors);
            c.commands().pushConstants(resolveParams(c));
            c.commands().dispatch(groups[0], groups[1], 1);
        });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.bsdfLuts, rg::Access::StorageRead, kCompute);
    pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
    pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
    readSky(pass);
    auto& signals = ids.signals;
    for (rg::TextureId* t : {&signals.specular, &signals.diffuseAlbedo, &signals.specularAlbedo,
                             &signals.emission, &signals.direct, &ids.motion}) {
        *t = pass.write(*t, rg::Access::StorageWrite, kCompute);
    }
    for (rg::TextureId& t : ids.gbuffer) {
        t = pass.write(t, rg::Access::StorageWrite, kCompute);
    }
    writeTextureFeedback(pass);
}

#if !defined(KAGAMI_SHIPPING) || !KAGAMI_SHIPPING
void Renderer::Impl::declareSolid(bool entityColor) {
    // KagamiCheckStrip.cmake looks for "kagami_solid_view_pass" to verify shipping builds strip it.
    auto pass = graph.addPass("kagami_solid_view_pass", rhi::QueueType::Graphics,
                              [this, entityColor](rg::PassContext& c) {
                                  c.commands().bindPipeline(pipelines.solid);
                                  c.commands().pushConstants(gpu::SolidParams{
                                      .frame = frameAddress,
                                      .visibility = storageSlot(c, ids.visibility),
                                      .position = storageSlot(c, ids.gbuffer[0]),
                                      .normal = storageSlot(c, ids.gbuffer[1]),
                                      .albedo = storageSlot(c, ids.gbuffer[3]),
                                      .emission = storageSlot(c, ids.signals.emission),
                                      .radiance = storageSlot(c, ids.radiance),
                                      .entityColor = entityColor ? 1U : 0U});
                                  c.commands().dispatch(groups[0], groups[1], 1);
                              });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
    pass.read(ids.gbuffer[0], rg::Access::StorageRead, kCompute);
    pass.read(ids.gbuffer[1], rg::Access::StorageRead, kCompute);
    pass.read(ids.gbuffer[3], rg::Access::StorageRead, kCompute);
    pass.read(ids.signals.emission, rg::Access::StorageRead, kCompute);
    ids.radiance = pass.write(ids.radiance, rg::Access::StorageWrite, kCompute);
}
#endif

void Renderer::Impl::declareLighting(bool reference) {
    declareBsdfLuts();
    declareResolve();
    frameTracedRays = true;
    if (reference) {
        auto pass =
            graph.addPass("reference_pt", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.reference);
                c.commands().pushConstants(gpu::ReferenceParams{
                    .frame = frameAddress, .radiance = storageSlot(c, ids.radiance), .padding = 0});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(ids.bsdfLuts, rg::Access::StorageRead, kCompute);
        pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
        pass.read(ids.tlasTransmissive, rg::Access::AccelerationStructureRead, kCompute);
        readSky(pass);
        ids.radiance = pass.write(ids.radiance, rg::Access::StorageWrite, kCompute);
        return;
    }
    declareMirrors();
    declareDirectAndIndirect();
}

void Renderer::Impl::commitHistories(Accumulation accumulation) {
    const bool temporal = accumulation == Accumulation::Temporal;
    const bool converge = accumulation == Accumulation::Converge;
    const std::uint32_t out = 1 - historyParity;
    history[out].written = history[out].written || !temporal;
    if (upscaled) {
        taauHistory[out].written = taauHistory[out].texture.isValid();
        steadyLight[out].written = steadyLight[out].texture.isValid();
        lightWays[out].written = lightWays[out].texture.isValid();
        colorHistory[out].written = colorHistory[out].texture.isValid();
        nativeDepths[out].written = nativeDepths[out].texture.isValid();
    }
    taauValid = upscaled;
    if (toonPass) {
        toonHistory[out].written = true;
        toonSurfaces[out].written = true;
    }
    toonValid = toonPass;
    prevInternalExtent = frameExtent;
    bsdfLutsWritten = true;
    if (atmosphere.active) {
        atmosphere.lutsWritten = true;
        atmosphere.skyViewWritten = true;
        atmosphere.aerialWritten = true;
        atmosphere.written = atmosphere.frame;
    }
    if (!converge) {
        cacheWritten = true;
        clearCache = false;
        cacheStagedExposure = autoExposure.previousExposure;
    }
    lightingStepped = frameLightingSteps;
    historyLighting = frameLighting;
    historyLightKeys.swap(frameLightKeys);
    historyLights.swap(frameLights);
    lastAccumulation = accumulation;
    menuShown = false;
    historyParity = out;
}

Result<void> Renderer::Impl::prepareLitFrame(const FrameDesc& frame, std::uint32_t slotIndex) {
    if (wasSolid) {
        // Returning from solid view restarts every temporal history (RFC 0006 §3.8).
        taauValid = false;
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
    declareGeometry(target.readbacks);
    declareCullStats(slot);
    declareBsdfLuts();
    declareResolve();
    declareSolid(frame.view == DebugView::SolidEntity);
    if (auto r = declareTextureFeedbackReadback(slotIndex); !r) {
        return r;
    }
    const bool resetSolidTaau = frame.resetHistory || !wasSolid || frame.view != lastView;
    declareUpscaler(frame.camera, resetSolidTaau);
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
    beginFitScale(frame, target);
    auto begun = beginUpscaling(frame, target);
    while (!begun && begun.error().code == ErrorCode::OutOfMemory && lowerFitScale(frame, target)) {
        begun = beginUpscaling(frame, target); // The network did not fit in the previous frame.
    }
    if (!begun) {
        return begun;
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
    const std::uint32_t savedColdCacheFrames = coldCacheFrames;
    const float savedCacheFadeShare = cacheFadeShare;
    const bool savedClearCache = clearCache;
    const std::uint32_t savedJitterIndex = jitterIndex;
    const bool savedLampStepped = lampStepped;
    auto drawn = drawFrame(frame, target, *output, slotIndex);
    std::string overrun;
    while (!drawn && drawn.error().code == ErrorCode::OutOfMemory && lowerFitScale(frame, target)) {
        overrun = std::move(drawn.error().message);
        autoExposure.previousExposure = previousExposure;
        coldCacheFrames = savedColdCacheFrames;
        cacheFadeShare = savedCacheFadeShare;
        clearCache = savedClearCache;
        jitterIndex = savedJitterIndex;
        lampStepped = savedLampStepped;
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
    if (!overrun.empty()) {
        logInfo("{}x{} renders at {}x{}: {}", nativeExtent.width, nativeExtent.height,
                allocExtent.width, allocExtent.height, overrun);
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
    // The shorter memory of the cache (kCacheFadeKept) follows light that glides. Starting over
    // shook everything in view. So it does for a lamp among many that steps.
    const bool among = !glides && sameSky && emitterTable.changedShare < kLampAmongMany &&
                       lightsGlide(directionalOf(historyLights), directionalOf(frameLights));
    const bool lampSteps = std::exchange(lampStepped, among);
    lampsSwitch = emitterTable.powerSwitched || (among && !lampSteps);
    dynamicLighting |= !same || lampsSwitch;
    double dirShare = 0.0;
    if (!same) {
        dirShare = glides ? directionalMoveShare(historyLights, frameLights) : 1.0;
    }
    movingLightShare = sameSky && !lampsSwitch
                           ? static_cast<float>(std::max(emitterTable.movingShare, dirShare))
                           : 1.0F;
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
    // Clear the cache on a discrete lighting step (D-b), but not on every frame of continuous
    // animated lighting (such as sunrise), where cacheFadeShare decays it smoothly.
    clearCache = clearCache || frame.resetHistory || (frameLightingSteps && !lightingStepped);
    // Starts over on a discrete lighting step (D-b), but not under animated lights.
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
    declareGeometry(target.readbacks);
    declareCullStats(slot);
    // After the passes that do without it: they go to the GPU first, and overlap its build.
    declareTlas(slot);
    if (auto r = declareAcoustics(frame, slotIndex); !r) {
        return r;
    }
    declareSky();
    declareLighting(converge); // Declares the fog passes as well.
    if (!converge) {
        declareToon(frame, resetFilters);
        declareLightCompose();
    }
    declareTranslucent();
    if (!temporal) {
        declareAccumulation(frame);
    }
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

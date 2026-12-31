// SPDX-License-Identifier: Apache-2.0
// The lighting grid (docs/rendering.md §6.4): with FrameDesc::lightingDivisor k > 1 the lighting,
// denoising and refraction passes run on one pixel of every k x k block of internal pixels, another
// one each frame. To them it is a frame of its own, k times smaller, whose jitter moves its samples
// onto the picked pixels.

#include "history_textures.hpp"

#include <kagami/core/math.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <utility>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
constexpr std::uint32_t kMaxLightingDivisor = 4;

[[nodiscard]] platform::Extent divided(platform::Extent e, std::uint32_t divisor) {
    return {.width = (e.width + divisor - 1) / divisor,
            .height = (e.height + divisor - 1) / divisor};
}

FrameIds::PixelSamples importSamples(rg::RenderGraph& graph,
                                     std::span<const HistoryTexture, 2> samples,
                                     std::uint32_t parity, std::string_view name) {
    const auto import = [&](const HistoryTexture& h) {
        return graph.importTexture(
            h.texture,
            rg::ImportDesc{.state = h.written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    return {.in = import(samples[parity]), .out = import(samples[1 - parity])};
}

} // namespace

void Renderer::Impl::beginLightingGrid(const FrameDesc& frame,
                                       const gpu::FrameConstants& constants) {
    const bool averaged = upscaled && !reconstructs && !isSolidView(frame.view) &&
                          frame.accumulation == Accumulation::Temporal;
    lightingDivisor =
        averaged && !toonPass ? std::clamp(frame.lightingDivisor, 1U, kMaxLightingDivisor) : 1;
    otherGrid = {};
    if (lightingDivisor == 1) {
        prevLightingExtent = {};
        return;
    }
    const std::uint32_t k = lightingDivisor;
    otherGrid.extent = divided(frameExtent, k);
    otherGrid.alloc = divided(allocExtent, k);
    otherGrid.groups = {(otherGrid.extent.width + 7) / 8, (otherGrid.extent.height + 7) / 8};
    // Every k frames cover the columns and the rows of the block, every k² its pixels.
    const std::uint32_t n = frame.frameIndex % (k * k);
    lightingPick = {n % k, ((n / k) + n) % k};
    const auto jitterOf = [k](std::uint32_t pick, float pixelJitter) {
        return ((static_cast<float>(pick) + 0.5F + pixelJitter) / static_cast<float>(k)) - 0.5F;
    };
    lightingJitter = {jitterOf(lightingPick.x, constants.jitter.x),
                      jitterOf(lightingPick.y, constants.jitter.y)};
    if (prevLightingExtent.width == 0) {
        prevLightingExtent = otherGrid.extent;
        prevLightingJitter = lightingJitter;
    }
}

gpu::FrameConstants Renderer::Impl::lightingConstants(gpu::FrameConstants constants,
                                                      const Mat4& viewProjection,
                                                      const Mat4& inverseViewProjection,
                                                      const Mat4& previousViewProjection) const {
    const platform::Extent extent = otherGrid.extent;
    // The grid reaches past the frame where the divisor does not divide its extent.
    const auto reach = [this](std::uint32_t grid, std::uint32_t pixels) {
        return static_cast<float>(grid * lightingDivisor) / static_cast<float>(pixels);
    };
    const float ax = reach(extent.width, frameExtent.width);
    const float ay = reach(extent.height, frameExtent.height);
    const float jx = -2.0F * lightingJitter.x / static_cast<float>(extent.width);
    const float jy = -2.0F * lightingJitter.y / static_cast<float>(extent.height);
    const Mat4 grid{{{{1.0F / ax, 0, 0, (1.0F / ax) - 1.0F},
                      {0, 1.0F / ay, 0, (1.0F / ay) - 1.0F},
                      {0, 0, 1, 0},
                      {0, 0, 0, 1}}}};
    const Mat4 shift{{{{1, 0, 0, jx}, {0, 1, 0, jy}, {0, 0, 1, 0}, {0, 0, 0, 1}}}};
    // The inverse of shift * grid.
    const Mat4 back{{{{ax, 0, 0, ax - 1.0F - (ax * jx)},
                      {0, ay, 0, ay - 1.0F - (ay * jy)},
                      {0, 0, 1, 0},
                      {0, 0, 0, 1}}}};
    constants.viewProjection = toGpu(shift * grid * viewProjection);
    constants.inverseViewProjection = toGpu(inverseViewProjection * back);
    constants.prevViewProjection = toGpu(grid * previousViewProjection);
    constants.extent = {extent.width, extent.height};
    constants.flags |= gpu::kFrameLightingGrid;
    constants.jitter = lightingJitter;
    constants.prevJitter = prevLightingJitter;
    constants.prevInternalExtent = {prevLightingExtent.width, prevLightingExtent.height};
    return constants;
}

void Renderer::Impl::swapGrids() {
    if (lightingDivisor == 1) {
        return;
    }
    std::swap(frameAddress, otherGrid.address);
    std::swap(frameExtent, otherGrid.extent);
    std::swap(allocExtent, otherGrid.alloc);
    std::swap(groups, otherGrid.groups);
    std::swap(ids.visibility, otherGrid.visibility);
    std::swap(ids.motion, otherGrid.motion);
    std::swap(ids.reactive, otherGrid.reactive);
    std::swap(ids.gbuffer, otherGrid.gbuffer);
    std::swap(ids.signals, otherGrid.signals);
}

void Renderer::Impl::declareLightingInputs() {
    using U = rhi::TextureUsage;
    swapGrids();
    ids.imageMotion = createTarget(rhi::Format::Rgba16Float, U::Storage, "image_motion");
    if (lightingDivisor == 1) {
        return;
    }
    const auto target = [this](rhi::Format format, std::string_view name) {
        return createTarget(format, U::Storage, name);
    };
    constexpr auto kHalf = rhi::Format::Rgba16Float;
    ids.visibility = target(rhi::Format::Rg32Uint, "lit_visibility");
    ids.motion = target(rhi::Format::Rg32Float, "lit_motion");
    ids.reactive = target(rhi::Format::R8Unorm, "lit_reactive");
    ids.gbuffer = {target(rhi::Format::Rgba32Float, "lit_position"), target(kHalf, "lit_normal"),
                   target(kHalf, "lit_geometric"), target(kHalf, "lit_albedo"),
                   target(rhi::Format::R16Float, "lit_lod_offset")};
    ids.signals = {target(kHalf, "diff_radiance"),
                   target(kHalf, "spec_radiance"),
                   target(kHalf, "lit_diff_albedo"),
                   target(kHalf, "lit_spec_albedo"),
                   {},
                   target(kHalf, "direct_radiance"),
                   target(kHalf, "direct_direction")};
    auto pass = addLightingPass("lighting_inputs", [this](rg::PassContext& c) {
        const Grid& all = otherGrid;
        c.commands().bindPipeline(pipelines.lightingInputs);
        c.commands().pushConstants(
            gpu::LightingInputsParams{.frame = all.address,
                                      .lighting = frameAddress,
                                      .sourceVisibility = storageSlot(c, all.visibility),
                                      .targetVisibility = storageSlot(c, ids.visibility),
                                      .pick = lightingPick,
                                      .divisor = lightingDivisor});
        c.commands().dispatch(groups[0], groups[1], 1);
    });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(otherGrid.visibility, rg::Access::StorageRead, kCompute);
    ids.visibility = pass.write(ids.visibility, rg::Access::StorageWrite, kCompute);
    declareResolve();
}

void Renderer::Impl::declareGlassInputs() {
    auto& r = ids.refraction;
    const auto target = [this](rhi::Format format, std::string_view name) {
        return createTarget(format, rhi::TextureUsage::Storage, name);
    };
    r.visibility = target(rhi::Format::Rg32Uint, "lit_translucent_visibility");
    r.motion = target(rhi::Format::Rg32Float, "lit_translucent_motion");
    r.reactive = target(rhi::Format::R8Unorm, "lit_translucent_reactive");
    auto pass = addLightingPass("lighting_inputs_glass", [this](rg::PassContext& c) {
        const auto& t = ids.refraction;
        c.commands().bindPipeline(pipelines.lightingInputs);
        c.commands().pushConstants(
            gpu::LightingInputsParams{.frame = otherGrid.address,
                                      .lighting = frameAddress,
                                      .sourceVisibility = storageSlot(c, t.frameVisibility),
                                      .targetVisibility = storageSlot(c, t.visibility),
                                      .pick = lightingPick,
                                      .divisor = lightingDivisor,
                                      .glass = 1,
                                      .sourceMotion = storageSlot(c, t.frameMotion),
                                      .targetMotion = storageSlot(c, t.motion),
                                      .targetReactive = storageSlot(c, t.reactive)});
        c.commands().dispatch(groups[0], groups[1], 1);
    });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(r.frameVisibility, rg::Access::StorageRead, kCompute);
    pass.read(r.frameMotion, rg::Access::StorageRead, kCompute);
    for (rg::TextureId* t : {&r.visibility, &r.motion, &r.reactive}) {
        *t = pass.write(*t, rg::Access::StorageWrite, kCompute);
    }
}

Result<void> Renderer::Impl::ensurePixelSamples(std::array<HistoryTexture, 2>& samples,
                                                std::string_view name) const {
    const bool sparse = lightingDivisor > 1;
    auto next = allocateHistoryTextures<2>(*device, [&](std::size_t) {
        return rhi::TextureDesc{.width = sparse ? allocExtent.width : 1,
                                .height = sparse ? allocExtent.height : 1,
                                .format = rhi::Format::Rg32Uint,
                                .usage = rhi::TextureUsage::Storage,
                                .category = rhi::MemoryCategory::TransientTargets,
                                .debugName = name};
    });
    if (!next) {
        return std::unexpected(next.error());
    }
    retireHistoryTextures(*device, samples);
    samples = *next;
    return {};
}

void Renderer::Impl::declareSpecularGather(const std::array<rg::TextureId, 4>& filtered,
                                           bool reset) {
    auto& samples = ids.specularSamples;
    samples = importSamples(graph, specularSamples, historyParity, "specular_samples");
    const bool valid = !reset && denoiserValid && specularSamples.at(historyParity).written &&
                       frameExtent == prevInternalExtent;
    auto pass = graph.addPass(
        "specular_gather", rhi::QueueType::Graphics, [this, filtered, valid](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.specularGather);
            c.commands().pushConstants(
                gpu::SpecularGatherParams{.frame = frameAddress,
                                          .visibility = storageSlot(c, ids.visibility),
                                          .normal = storageSlot(c, ids.gbuffer[1]),
                                          .diffuseAlbedo = storageSlot(c, ids.signals[2]),
                                          .specularAlbedo = storageSlot(c, ids.signals[3]),
                                          .motion = storageSlot(c, ids.motion),
                                          .litMotion = storageSlot(c, otherGrid.motion),
                                          .specular = storageSlot(c, otherGrid.signals[1]),
                                          .direct = storageSlot(c, otherGrid.signals[5]),
                                          .filtered = {.diffuse = storageSlot(c, filtered[0]),
                                                       .specular = storageSlot(c, filtered[1]),
                                                       .direct = storageSlot(c, filtered[2])},
                                          .dynamic = storageSlot(c, ids.denoiserOut[kDnDynamic]),
                                          .samplesIn = storageSlot(c, ids.specularSamples.in),
                                          .samples = storageSlot(c, ids.specularSamples.out),
                                          .pick = lightingPick,
                                          .divisor = lightingDivisor,
                                          .historyValid = valid ? 1U : 0U});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    for (const rg::TextureId t :
         {ids.visibility, ids.gbuffer[1], ids.signals[2], ids.signals[3], ids.motion,
          otherGrid.motion, otherGrid.signals[1], otherGrid.signals[5], ids.denoiserOut[kDnDynamic],
          samples.in, filtered[0], filtered[1], filtered[2]}) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    samples.out = pass.write(samples.out, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareGlassGather(bool reset) {
    auto& r = ids.refraction;
    r.samples = importSamples(graph, glassSamples, historyParity, "glass_samples");
    const bool valid = !reset && translucentValid && glassSamples.at(historyParity).written &&
                       frameExtent == prevInternalExtent;
    auto pass =
        graph.addPass("glass_gather", rhi::QueueType::Graphics, [this, valid](rg::PassContext& c) {
            const auto& t = ids.refraction;
            c.commands().bindPipeline(pipelines.glassGather);
            c.commands().pushConstants(
                gpu::GlassGatherParams{.frame = frameAddress,
                                       .visibility = storageSlot(c, t.frameVisibility),
                                       .motion = storageSlot(c, t.frameMotion),
                                       .litVisibility = storageSlot(c, t.visibility),
                                       .layer = storageSlot(c, t.layer),
                                       .reflection = storageSlot(c, t.reflection),
                                       .through = storageSlot(c, t.through),
                                       .place = storageSlot(c, t.place),
                                       .radiance = storageSlot(c, ids.radiance),
                                       .samplesIn = storageSlot(c, t.samples.in),
                                       .samples = storageSlot(c, t.samples.out),
                                       .pick = lightingPick,
                                       .divisor = lightingDivisor,
                                       .historyValid = valid ? 1U : 0U});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    for (const rg::TextureId t : {r.frameVisibility, r.frameMotion, r.visibility, r.layer,
                                  r.reflection, r.through, r.place, ids.radiance, r.samples.in}) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    r.samples.out = pass.write(r.samples.out, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareGlassUpsample(rg::TextureId& layer) {
    auto pass = graph.addPass(
        "translucent_upsample", rhi::QueueType::Graphics, [this, layer](rg::PassContext& c) {
            const auto& t = ids.refraction;
            c.commands().bindPipeline(pipelines.translucentUpsample);
            c.commands().pushConstants(
                gpu::TranslucentUpsampleParams{.frame = frameAddress,
                                               .lighting = otherGrid.address,
                                               .visibility = storageSlot(c, t.frameVisibility),
                                               .litVisibility = storageSlot(c, t.visibility),
                                               .litLayer = storageSlot(c, t.layer),
                                               .layer = storageSlot(c, layer),
                                               .litMotion = storageSlot(c, t.motion),
                                               .motion = storageSlot(c, ids.motion),
                                               .litReactive = storageSlot(c, t.reactive),
                                               .reactive = storageSlot(c, ids.reactive),
                                               .divisor = lightingDivisor,
                                               .through = storageSlot(c, t.throughOut),
                                               .place = storageSlot(c, t.place),
                                               .radiance = storageSlot(c, ids.radiance),
                                               .samples = storageSlot(c, t.samples.out),
                                               .samplesIn = storageSlot(c, t.samples.in)});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    const auto& r = ids.refraction;
    for (const rg::TextureId t :
         {r.frameVisibility, r.visibility, r.layer, r.motion, r.reactive, r.throughOut, r.place,
          ids.radiance, r.samples.in, r.samples.out}) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    layer = pass.write(layer, rg::Access::StorageWrite, kCompute);
    ids.motion = pass.write(ids.motion, rg::Access::StorageWrite, kCompute);
    ids.reactive = pass.write(ids.reactive, rg::Access::StorageWrite, kCompute);
    graph.exportTexture(ids.refraction.samples.in, kComputeRead);
    graph.exportTexture(ids.refraction.samples.out, kComputeRead);
}

} // namespace kagami::renderer

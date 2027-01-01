// SPDX-License-Identifier: Apache-2.0
// Non-lighting post-processing on the native scene radiance, before the DRT (docs/rendering.md
// §11, Charter §10.1).

#include "renderer_impl.hpp"

#include <kagami/core/math.hpp>
#include <kagami/shader_lib/passes.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <string_view>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;

[[nodiscard]] std::uint32_t groupCount(std::uint32_t size) {
    return (size + 7U) / 8U;
}

[[nodiscard]] gpu::Float3 toGpu(const Vec3& v) {
    return {v.x, v.y, v.z};
}

} // namespace

void Renderer::Impl::declareDof(const CameraDesc& camera) {
    if (camera.fNumber <= 0.0F || camera.orthographicHeight > 0.0F) {
        return;
    }
    const Vec3 forward = rotate(camera.rotation, Vec3{0.0F, 0.0F, -1.0F});
    // Tilt-shift: the focus plane's normal is forward turned by the camera-relative yaw and pitch.
    const Quat tilt = camera.rotation *
                      quatFromAxisAngle(Vec3{0.0F, 1.0F, 0.0F}, camera.tiltShift[1]) *
                      quatFromAxisAngle(Vec3{1.0F, 0.0F, 0.0F}, camera.tiltShift[0]);
    // CoC diameter on the sensor (f / N) * f * (1 - zf / z) / (zf - f), over the sensor height
    // 2 f tan(fov / 2), times the native height, halved to a radius.
    const float cocScale = camera.focalLength * static_cast<float>(nativeExtent.height) /
                           (4.0F * camera.fNumber * std::tan(0.5F * camera.verticalFov));
    const gpu::UInt2 native{nativeExtent.width, nativeExtent.height};
    const gpu::UInt2 halfExtent{(native.x + 1U) / 2U, (native.y + 1U) / 2U};
    const gpu::UInt2 tileExtent{(halfExtent.x + 7U) / 8U, (halfExtent.y + 7U) / 8U};
    const auto target = [this](gpu::UInt2 extent, rhi::Format format, std::string_view name) {
        return graph.createTexture(
            rhi::TextureDesc{.width = extent.x,
                             .height = extent.y,
                             .format = format,
                             .usage = rhi::TextureUsage::Storage,
                             .category = rhi::MemoryCategory::TransientTargets,
                             .debugName = name});
    };
    ids.dof = {target(halfExtent, rhi::Format::Rgba32Float, "dof_half"),
               target(tileExtent, rhi::Format::R32Float, "dof_tiles"),
               target(halfExtent, rhi::Format::Rgba32Float, "dof_far"),
               target(halfExtent, rhi::Format::Rgba32Float, "dof_near"),
               target(native, rhi::Format::R32Float, "dof_coc")};
    dof = gpu::DofParams{.extent = {frameExtent.width, frameExtent.height},
                         .nativeExtent = native,
                         .halfExtent = halfExtent,
                         .forward = toGpu(forward),
                         .focusNormal = toGpu(rotate(tilt, Vec3{0.0F, 0.0F, -1.0F})),
                         .focusDistance = camera.focusDistance,
                         .focalLength = camera.focalLength,
                         .cocScale = cocScale};
    // Every pass gets every slot; callbacks read the ids at execution.
    const auto record = [](Impl& impl, rg::PassContext& c, rhi::PipelineHandle pipeline,
                           gpu::UInt2 size) {
        gpu::DofParams params = impl.dof;
        params.radiance = storageSlot(c, impl.ids.output);
        params.position = storageSlot(c, impl.ids.gbuffer[0]);
        params.halved = storageSlot(c, impl.ids.dof[0]);
        params.tiles = storageSlot(c, impl.ids.dof[1]);
        params.far = storageSlot(c, impl.ids.dof[2]);
        params.near = storageSlot(c, impl.ids.dof[3]);
        params.coc = storageSlot(c, impl.ids.dof[4]);
        c.commands().bindPipeline(pipeline);
        c.commands().pushConstants(params);
        c.commands().dispatch(groupCount(size.x), groupCount(size.y), 1);
    };
    auto& [halved, tiles, far, near, coc] = ids.dof;
    {
        auto pass = graph.addPass("dof_prepare", rhi::QueueType::Graphics,
                                  [this, record, halfExtent](rg::PassContext& c) {
                                      record(*this, c, pipelines.dofPrepare, halfExtent);
                                  });
        pass.read(ids.output, rg::Access::StorageRead, kCompute);
        pass.read(ids.gbuffer[0], rg::Access::StorageRead, kCompute);
        halved = pass.write(halved, rg::Access::StorageWrite, kCompute);
        coc = pass.write(coc, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass("dof_tiles", rhi::QueueType::Graphics,
                                  [this, record, tileExtent](rg::PassContext& c) {
                                      record(*this, c, pipelines.dofTiles, tileExtent);
                                  });
        pass.read(halved, rg::Access::StorageRead, kCompute);
        tiles = pass.write(tiles, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass("dof_gather", rhi::QueueType::Graphics,
                                  [this, record, halfExtent](rg::PassContext& c) {
                                      record(*this, c, pipelines.dofGather, halfExtent);
                                  });
        pass.read(halved, rg::Access::StorageRead, kCompute);
        pass.read(tiles, rg::Access::StorageRead, kCompute);
        far = pass.write(far, rg::Access::StorageWrite, kCompute);
        near = pass.write(near, rg::Access::StorageWrite, kCompute);
    }
    auto pass = graph.addPass("dof_composite", rhi::QueueType::Graphics,
                              [this, record, native](rg::PassContext& c) {
                                  record(*this, c, pipelines.dofComposite, native);
                              });
    pass.read(coc, rg::Access::StorageRead, kCompute);
    pass.read(halved, rg::Access::StorageRead, kCompute);
    pass.read(far, rg::Access::StorageRead, kCompute);
    pass.read(near, rg::Access::StorageRead, kCompute);
    ids.output = pass.write(ids.output, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareMotionBlur(const CameraDesc& camera) {
    if (camera.shutterAngle <= 0.0F) {
        return;
    }
    constexpr std::uint32_t kTile = gpu::kMotionBlurTile;
    const gpu::UInt2 native{nativeExtent.width, nativeExtent.height};
    const gpu::UInt2 tileExtent{(native.x + kTile - 1U) / kTile, (native.y + kTile - 1U) / kTile};
    const auto target = [this](gpu::UInt2 extent, rhi::Format format, std::string_view name) {
        return graph.createTexture(
            rhi::TextureDesc{.width = extent.x,
                             .height = extent.y,
                             .format = format,
                             .usage = rhi::TextureUsage::Storage,
                             .category = rhi::MemoryCategory::TransientTargets,
                             .debugName = name});
    };
    ids.motionBlur = {target(native, rhi::Format::Rgba32Float, "motion_blurred"),
                      target(native, rhi::Format::Rgba16Float, "motion_velocity"),
                      target(tileExtent, rhi::Format::Rgba16Float, "motion_tiles")};
    motionBlur = gpu::MotionBlurParams{
        .frame = frameAddress, .shutter = camera.shutterAngle / (2.0F * std::numbers::pi_v<float>)};
    // Dispatches `workgroups`; every pass gets every slot, and callbacks read the ids at execution.
    const auto record = [](Impl& impl, rg::PassContext& c, rhi::PipelineHandle pipeline,
                           gpu::UInt2 workgroups) {
        gpu::MotionBlurParams params = impl.motionBlur;
        params.radiance = storageSlot(c, impl.ids.output);
        params.blurred = storageSlot(c, impl.ids.motionBlur[0]);
        params.motion = storageSlot(c, impl.ids.motion);
        params.position = storageSlot(c, impl.ids.gbuffer[0]);
        params.velocity = storageSlot(c, impl.ids.motionBlur[1]);
        params.tiles = storageSlot(c, impl.ids.motionBlur[2]);
        c.commands().bindPipeline(pipeline);
        c.commands().pushConstants(params);
        c.commands().dispatch(workgroups.x, workgroups.y, 1);
    };
    const gpu::UInt2 pixelGroups{nativeGroups[0], nativeGroups[1]};
    auto& [blurred, velocity, tiles] = ids.motionBlur;
    {
        auto pass = graph.addPass("motion_prepare", rhi::QueueType::Graphics,
                                  [this, record, pixelGroups](rg::PassContext& c) {
                                      record(*this, c, pipelines.motionPrepare, pixelGroups);
                                  });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(ids.motion, rg::Access::StorageRead, kCompute);
        pass.read(ids.gbuffer[0], rg::Access::StorageRead, kCompute);
        velocity = pass.write(velocity, rg::Access::StorageWrite, kCompute);
    }
    {
        // One kTile x kTile workgroup per tile.
        auto pass = graph.addPass("motion_tiles", rhi::QueueType::Graphics,
                                  [this, record, tileExtent](rg::PassContext& c) {
                                      record(*this, c, pipelines.motionTiles, tileExtent);
                                  });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(velocity, rg::Access::StorageRead, kCompute);
        tiles = pass.write(tiles, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass("motion_blur", rhi::QueueType::Graphics,
                                  [this, record, pixelGroups](rg::PassContext& c) {
                                      record(*this, c, pipelines.motionBlur, pixelGroups);
                                  });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(ids.output, rg::Access::StorageRead, kCompute);
        pass.read(velocity, rg::Access::StorageRead, kCompute);
        pass.read(tiles, rg::Access::StorageRead, kCompute);
        blurred = pass.write(blurred, rg::Access::StorageWrite, kCompute);
    }
    auto pass = graph.addPass("motion_resolve", rhi::QueueType::Graphics,
                              [this, record, pixelGroups](rg::PassContext& c) {
                                  record(*this, c, pipelines.motionResolve, pixelGroups);
                              });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(blurred, rg::Access::StorageRead, kCompute);
    pass.read(tiles, rg::Access::StorageRead, kCompute);
    ids.output = pass.write(ids.output, rg::Access::StorageWrite, kCompute);
}

// Each spike line is a chain of kGlarePasses streak passes over the quarter-resolution level 1,
// tap spacing 1, 4 and 16 texels (reach 3 * 21 = 63 texels, 252 native pixels either side),
// ping-ponging between two scratch targets; the last pass adds the line into the starburst, which
// glare_composite blends into the scene. kGlareAttenuation^63 ~ 1e-4 lets even sun-bright
// sources taper out before the reach ends instead of stopping in a hard bar. Quarter resolution
// keeps the whole effect at 0.2 ms at 1440p on an RX 7900 XT (6.3 ms as a native-resolution
// gather).
void Renderer::Impl::declareGlare(rg::TextureId source, gpu::UInt2 extent, std::uint32_t lines,
                                  float intensity) {
    constexpr std::uint32_t kGlarePasses = 3;
    constexpr float kGlareAttenuation = 0.86F; // Per quarter-resolution texel.
    const auto scratch = [&](const char* name) {
        return graph.createTexture(
            rhi::TextureDesc{.width = extent.x,
                             .height = extent.y,
                             .format = rhi::Format::Rgba32Float,
                             .usage = rhi::TextureUsage::Storage,
                             .category = rhi::MemoryCategory::TransientTargets,
                             .debugName = name});
    };
    std::array<rg::TextureId, 2> pingPong{scratch("glare_streak"), scratch("glare_streak")};
    rg::TextureId starburst = scratch("glare_starburst");
    const float pi = std::numbers::pi_v<float>;
    for (std::uint32_t line = 0; line < lines; ++line) {
        const float angle = pi * static_cast<float>(line) / static_cast<float>(lines);
        rg::TextureId from = source;
        float spacing = 1.0F;
        for (std::uint32_t i = 0; i < kGlarePasses; ++i, spacing *= 4.0F) {
            const bool last = i + 1 == kGlarePasses;
            rg::TextureId& target = last ? starburst : pingPong.at(i % 2U);
            const gpu::GlareParams params{
                .source = 0,
                .target = 0,
                .accumulate = last && line > 0 ? 1U : 0U,
                .extent = extent,
                .offset = {spacing * std::cos(angle), spacing * std::sin(angle)},
                .decay = std::pow(kGlareAttenuation, spacing),
                .scale = last ? 1.0F / static_cast<float>(lines) : 1.0F};
            const rg::TextureId input = from;
            const rg::TextureId output = target;
            auto pass = graph.addPass("glare_streak", rhi::QueueType::Graphics,
                                      [this, input, output, params](rg::PassContext& c) {
                                          gpu::GlareParams bound = params;
                                          bound.source = storageSlot(c, input);
                                          bound.target = storageSlot(c, output);
                                          c.commands().bindPipeline(pipelines.glareStreak);
                                          c.commands().pushConstants(bound);
                                          c.commands().dispatch(groupCount(bound.extent.x),
                                                                groupCount(bound.extent.y), 1);
                                      });
            pass.read(input, rg::Access::StorageRead, kCompute);
            target = pass.write(output, rg::Access::StorageWrite, kCompute);
            from = target;
        }
    }
    auto pass = graph.addPass("glare_composite", rhi::QueueType::Graphics,
                              [this, starburst, extent, intensity](rg::PassContext& c) {
                                  const std::uint32_t slot = storageSlot(c, ids.output);
                                  c.commands().bindPipeline(pipelines.glareComposite);
                                  c.commands().pushConstants(gpu::BloomParams{
                                      .source = storageSlot(c, starburst),
                                      .target = slot,
                                      .added = slot,
                                      .sourceExtent = extent,
                                      .targetExtent = {nativeExtent.width, nativeExtent.height},
                                      .intensity = intensity});
                                  c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
                              });
    pass.read(starburst, rg::Access::StorageRead, kCompute);
    ids.output = pass.write(ids.output, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declarePost(const FrameDesc& frame) {
    const float bloom = frame.bloom;
    const float flare = frame.flare;
    // Blade edges diffract perpendicular to themselves; opposite edges of an even iris share a
    // line.
    const std::uint32_t blades = frame.camera.bladeCount;
    const std::uint32_t lines = blades % 2U == 0 ? blades / 2U : blades;
    const std::uint32_t glareLines = frame.glare > 0.0F ? lines : 0U;
    if (bloom <= 0.0F && flare <= 0.0F && glareLines == 0) {
        return;
    }
    // Level i is the native extent halved i + 1 times (rounded up). Levels hold what the
    // radiance does: a sun's overflows f16. Flare and glare alone need levels 0 and 1.
    const std::uint32_t levels = bloom > 0.0F ? gpu::kBloomLevels : 2U;
    std::array<rg::TextureId, gpu::kBloomLevels> down{};
    std::array<gpu::UInt2, gpu::kBloomLevels> extents{};
    gpu::UInt2 extent{nativeExtent.width, nativeExtent.height};
    for (std::uint32_t i = 0; i < levels; ++i) {
        extent = {(extent.x + 1U) / 2U, (extent.y + 1U) / 2U};
        extents.at(i) = extent;
        down.at(i) =
            graph.createTexture(rhi::TextureDesc{.width = extent.x,
                                                 .height = extent.y,
                                                 .format = rhi::Format::Rgba32Float,
                                                 .usage = rhi::TextureUsage::Storage,
                                                 .category = rhi::MemoryCategory::TransientTargets,
                                                 .debugName = "bloom_down"});
    }
    const gpu::UInt2 native{nativeExtent.width, nativeExtent.height};
    for (std::uint32_t i = 0; i < levels; ++i) {
        const rg::TextureId source = i == 0 ? ids.output : down.at(i - 1);
        const gpu::UInt2 sourceExtent = i == 0 ? native : extents.at(i - 1);
        const rg::TextureId target = down.at(i);
        const gpu::UInt2 targetExtent = extents.at(i);
        auto pass = graph.addPass(
            "bloom_down", rhi::QueueType::Graphics,
            [this, source, target, sourceExtent, targetExtent](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.bloomDown);
                c.commands().pushConstants(gpu::BloomParams{.source = storageSlot(c, source),
                                                            .target = storageSlot(c, target),
                                                            .sourceExtent = sourceExtent,
                                                            .targetExtent = targetExtent});
                c.commands().dispatch(groupCount(targetExtent.x), groupCount(targetExtent.y), 1);
            });
        pass.read(source, rg::Access::StorageRead, kCompute);
        down.at(i) = pass.write(target, rg::Access::StorageWrite, kCompute);
    }
    if (flare > 0.0F) {
        // Before bloom_up overwrites level 1 with its sum.
        const rg::TextureId ghosts = down.at(1);
        const gpu::UInt2 ghostExtent = extents.at(1);
        auto pass = graph.addPass("flare", rhi::QueueType::Graphics,
                                  [this, ghosts, ghostExtent, native, flare](rg::PassContext& c) {
                                      const std::uint32_t slot = storageSlot(c, ids.output);
                                      c.commands().bindPipeline(pipelines.flare);
                                      c.commands().pushConstants(
                                          gpu::BloomParams{.source = storageSlot(c, ghosts),
                                                           .target = slot,
                                                           .added = slot,
                                                           .sourceExtent = ghostExtent,
                                                           .targetExtent = native,
                                                           .intensity = flare});
                                      c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
                                  });
        pass.read(ghosts, rg::Access::StorageRead, kCompute);
        ids.output = pass.write(ids.output, rg::Access::StorageWrite, kCompute);
    }
    if (glareLines > 0) {
        // Before bloom_up overwrites level 1 with its sum.
        declareGlare(down.at(1), extents.at(1), glareLines, frame.glare);
    }
    if (bloom <= 0.0F) {
        return;
    }
    // up_i = mean of down_i and the smaller levels below up_{i+1}, in place in down_i: a sum could
    // leave the range of f16.
    for (std::uint32_t i = gpu::kBloomLevels - 1; i-- > 0;) {
        const rg::TextureId source = down.at(i + 1);
        const rg::TextureId target = down.at(i);
        const gpu::UInt2 sourceExtent = extents.at(i + 1);
        const gpu::UInt2 targetExtent = extents.at(i);
        const auto smaller = static_cast<float>(gpu::kBloomLevels - 1 - i);
        const float share = smaller / (smaller + 1.0F);
        auto pass = graph.addPass(
            "bloom_up", rhi::QueueType::Graphics,
            [this, source, target, sourceExtent, targetExtent, share](rg::PassContext& c) {
                const std::uint32_t slot = storageSlot(c, target);
                c.commands().bindPipeline(pipelines.bloomUp);
                c.commands().pushConstants(gpu::BloomParams{.source = storageSlot(c, source),
                                                            .target = slot,
                                                            .added = slot,
                                                            .sourceExtent = sourceExtent,
                                                            .targetExtent = targetExtent,
                                                            .intensity = share});
                c.commands().dispatch(groupCount(targetExtent.x), groupCount(targetExtent.y), 1);
            });
        pass.read(source, rg::Access::StorageRead, kCompute);
        down.at(i) = pass.write(target, rg::Access::StorageWrite, kCompute);
    }
    const rg::TextureId sum = down.at(0);
    const gpu::UInt2 sumExtent = extents.at(0);
    if (frame.camera.exposure == ExposureMode::Manual && !has(frameReadbacks, Readback::Radiance)) {
        // Only drt reads the result, and adds the bloom on the way.
        ids.bloom = {.sum = sum, .intensity = bloom};
        return;
    }
    auto pass =
        graph.addPass("bloom_composite", rhi::QueueType::Graphics,
                      [this, sum, sumExtent, native, bloom](rg::PassContext& c) {
                          const std::uint32_t slot = storageSlot(c, ids.output);
                          c.commands().bindPipeline(pipelines.bloomComposite);
                          c.commands().pushConstants(gpu::BloomParams{.source = storageSlot(c, sum),
                                                                      .target = slot,
                                                                      .added = slot,
                                                                      .sourceExtent = sumExtent,
                                                                      .targetExtent = native,
                                                                      .intensity = bloom});
                          c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
                      });
    pass.read(sum, rg::Access::StorageRead, kCompute);
    ids.output = pass.write(ids.output, rg::Access::StorageWrite, kCompute);
}

} // namespace kagami::renderer

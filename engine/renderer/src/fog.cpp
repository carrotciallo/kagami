// SPDX-License-Identifier: Apache-2.0
// Froxel volumetric fog (docs/rendering.md §4.5): Temporal and Mean frames with an active Fog run
// fog_tiles (the farthest surface per froxel column), fog_inject (in-scattering per froxel, blended
// into the reprojected history) and fog_integrate (front-to-back accumulation) after the radiance
// cache update, or before it in the first frame after a reset; the GI and specular rays take their
// segments' in-scattering from the source, and remodulate (dn_compose) and spatial apply the
// integrated volume to surfaces and the sky. Converge frames trace the fog in reference_pt.

#include "history_textures.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kSampled{.access = rg::Access::SampledRead, .stages = kCompute};

constexpr platform::Extent gridExtent(FogGrid grid) {
    switch (grid) {
    case FogGrid::Medium:
        return {gpu::kFroxelWidth / 2, gpu::kFroxelHeight / 2};
    case FogGrid::High:
        return {gpu::kFroxelWidth, gpu::kFroxelHeight};
    case FogGrid::Ultra:
        return {gpu::kFroxelWidth * 2, gpu::kFroxelHeight * 2};
    }
    return {gpu::kFroxelWidth, gpu::kFroxelHeight}; // Unreachable: GCC warns without a return.
}

constexpr float kFarthestFroxel = 100.0F; // Meters.

/// `distance` rounded down or up to one of few steps, so that a moving camera seldom changes the
/// slices: each change resamples the history.
float roundedDistance(float distance, float (*round)(float)) {
    constexpr float kStepsPerDoubling = 4.0F;
    return std::exp2(round(std::log2(1.0F + distance) * kStepsPerDoubling) / kStepsPerDoubling) -
           1.0F;
}

/// The distances along the camera rays between which `constants` and `volumes` have fog: a room
/// seen from outside gets all slices, instead of the few that a grid from the camera to
/// kFarthestFroxel has there.
gpu::Float2 froxelRange(const gpu::FrameConstants& constants,
                        std::span<const gpu::FogVolumeRecord> volumes) {
    constexpr gpu::Float2 kEverywhere{0.0F, kFarthestFroxel};
    if (constants.fogDensity > 0.0F) {
        return kEverywhere;
    }
    const gpu::Float4& eye = constants.eye;
    float nearest = kFarthestFroxel;
    float farthest = 0.0F;
    for (const gpu::FogVolumeRecord& volume : volumes) {
        // Of the box around it. Its axes are orthogonal, and each row takes one to [-1, 1].
        float nearSquared = 0.0F;
        float farSquared = 0.0F;
        float depth = 0.0F;
        float halfDepth = 0.0F;
        for (const gpu::Float4& row : volume.rows) {
            const Vec3 axis{row.x, row.y, row.z};
            const float axisSquared = dot(axis, axis);
            const float inside = std::max(std::abs(row.w) - 1.0F, 0.0F);
            const float outside = std::abs(row.w) + 1.0F;
            nearSquared += inside * inside / axisSquared;
            farSquared += outside * outside / axisSquared;
            const float along = -dot(axis, {eye.x, eye.y, eye.z}) / axisSquared;
            depth -= row.w * along;
            halfDepth += std::abs(along);
        }
        const bool orthographic = eye.w == 0.0F;
        const float from =
            orthographic ? std::max(depth - halfDepth, 0.0F) : std::sqrt(nearSquared);
        const float to = orthographic ? depth + halfDepth : std::sqrt(farSquared);
        if (to > 0.0F && from < kFarthestFroxel) {
            nearest = std::min(nearest, from);
            farthest = std::max(farthest, to);
        }
    }
    if (farthest <= 0.0F) {
        return kEverywhere;
    }
    return {roundedDistance(nearest, std::floor),
            std::min(roundedDistance(farthest, std::ceil), kFarthestFroxel)};
}

} // namespace

FogResources::FogResources(FogGrid grid) : extent(gridExtent(grid)) {}

Result<void> Renderer::Impl::gatherFogVolumes(const FrameDesc& frame, const Vec3d& origin) {
    scratchFogVolumes.clear();
    if (frame.fogVolumes.size() > gpu::kMaxFogVolumes) {
        return makeError(ErrorCode::InvalidArgument, "more than kMaxFogVolumes fog volumes");
    }
    for (const FogVolumeDesc& volume : frame.fogVolumes) {
        const Vec3& scale = volume.placement.scale;
        // Written so NaN fails the test.
        if (!(scale.x > 0.0F) || !(scale.y > 0.0F) || !(scale.z > 0.0F)) {
            return makeError(ErrorCode::InvalidArgument, "fog volumes need a positive box");
        }
        const FogDesc& medium = volume.medium;
        if (medium.density <= 0.0F) {
            continue;
        }
        const Vec3 center = toCameraRelative(volume.placement.position, origin);
        scratchFogVolumes.push_back({
            .rows = boxRows(volume.placement, center),
            .albedo = {medium.albedo[0], medium.albedo[1], medium.albedo[2]},
            .density = medium.density,
            .heightFalloff = medium.heightFalloff,
            .centerY = center.y,
            .g = medium.g,
            .shape =
                volume.shape == FogVolumeShape::Box ? gpu::kFogVolumeBox : gpu::kFogVolumeEllipsoid,
        });
    }
    return {};
}

Result<void> Renderer::Impl::prepareFog(const FrameDesc& frame, gpu::FrameConstants& constants) {
    const FogDesc& medium = frame.fog;
    constants.fogAlbedo = {medium.albedo[0], medium.albedo[1], medium.albedo[2]};
    constants.fogDensity = medium.density;
    constants.fogHeightFalloff = medium.heightFalloff;
    constants.fogG = medium.g;
    constants.fogVolumeCount = static_cast<std::uint32_t>(scratchFogVolumes.size());
    // Converge frames trace the fog themselves.
    fog.active = (medium.density > 0.0F || !scratchFogVolumes.empty()) &&
                 frame.accumulation != Accumulation::Converge;
    fog.historyValid = fog.historyValid && !frame.resetHistory;
    fog.shaftSuns = 0;
    fog.shaftMirrors = 0;
    if (!fog.active) {
        return {};
    }
    if (!fog.scattering.isValid()) {
        constexpr std::array<std::string_view, 9> kNames{
            "fog_source_0",    "fog_source_1",   "fog_direction_0",
            "fog_direction_1", "fog_indirect_0", "fog_indirect_1",
            "fog_scattering",  "fog_soft_0",     "fog_soft_1"};
        auto volumes = allocateHistoryTextures<9>(*device, [&](std::size_t i) {
            return rhi::TextureDesc{.width = fog.extent.width,
                                    .height = fog.extent.height,
                                    .depth = gpu::kFroxelDepth,
                                    .format = rhi::Format::Rgba16Float,
                                    .usage =
                                        rhi::TextureUsage::Sampled | rhi::TextureUsage::Storage,
                                    .debugName = kNames.at(i)};
        });
        if (!volumes) {
            return std::unexpected(volumes.error());
        }
        fog.source = {volumes->at(0).texture, volumes->at(1).texture};
        fog.direction = {volumes->at(2).texture, volumes->at(3).texture};
        fog.indirect = {volumes->at(4).texture, volumes->at(5).texture};
        fog.scattering = volumes->at(6).texture;
        fog.soft = {volumes->at(7).texture, volumes->at(8).texture};
    }
    constants.flags |= gpu::kFrameFroxelFog;
    // Fog everywhere has no bounds that a map could cover.
    if (medium.density <= 0.0F && frame.accumulation == Accumulation::Temporal) {
        constants.flags |= gpu::kFrameLightShafts;
        fog.shaftSuns = std::min(constants.directionalCount, gpu::kMaxShaftSuns);
        fog.shaftMirrors = constants.mirrorLightCount;
    }
    constants.fogScattering = device->sampledIndex(fog.scattering);
    constants.fogSource = device->sampledIndex(fog.source[1 - fog.parity]);
    constants.fogSourceDirection = device->sampledIndex(fog.direction[1 - fog.parity]);
    constants.fogSourceIndirect = device->sampledIndex(fog.indirect[1 - fog.parity]);
    constants.fogSampler = device->samplerIndex(clampSampler);
    fog.range = froxelRange(constants, scratchFogVolumes);
    constants.fogRange = fog.range;
    constants.prevFogRange = fog.historyValid ? fog.previousRange : fog.range;
    return {};
}

void Renderer::Impl::setFogGrid(FogGrid grid) {
    if (gridExtent(grid) != fog.extent) {
        destroyFog(); // Once the frames in flight are done with them.
        fog = FogResources(grid);
    }
}

void Renderer::Impl::destroyFog() const {
    for (const rhi::TextureHandle t :
         {fog.source[0], fog.source[1], fog.direction[0], fog.direction[1], fog.indirect[0],
          fog.indirect[1], fog.scattering, fog.soft[0], fog.soft[1]}) {
        device->destroyTexture(t);
    }
}

void Renderer::Impl::importFog() {
    if (!fog.active) {
        return;
    }
    const std::uint32_t out = 1 - fog.parity;
    const auto import = [this](rhi::TextureHandle t, bool written, std::string_view name) {
        return graph.importTexture(
            t, rg::ImportDesc{.state = written ? kSampled : rg::ResourceState{}, .name = name});
    };
    ids.fogHistory = import(fog.source[fog.parity], fog.sourceWritten[fog.parity], "fog_history");
    ids.fogSource = import(fog.source[out], fog.sourceWritten[out], "fog_source");
    ids.fogHistoryDirection =
        import(fog.direction[fog.parity], fog.sourceWritten[fog.parity], "fog_history_direction");
    ids.fogSourceDirection =
        import(fog.direction[out], fog.sourceWritten[out], "fog_source_direction");
    ids.fogHistoryIndirect =
        import(fog.indirect[fog.parity], fog.sourceWritten[fog.parity], "fog_history_indirect");
    ids.fogSourceIndirect =
        import(fog.indirect[out], fog.sourceWritten[out], "fog_source_indirect");
    ids.fogHistorySoft =
        import(fog.soft[fog.parity], fog.sourceWritten[fog.parity], "fog_history_soft");
    ids.fogSourceSoft = import(fog.soft[out], fog.sourceWritten[out], "fog_source_soft");
    ids.fogScattering = import(fog.scattering, fog.scatteringWritten, "fog_scattering");
}

void Renderer::Impl::declareFog() {
    if (!fog.active) {
        return;
    }
    const std::uint32_t historyValid = fog.historyValid ? 1U : 0U;
    const std::uint32_t groupsX = (fog.extent.width + 7) / 8;
    const std::uint32_t groupsY = (fog.extent.height + 7) / 8;

    rg::TextureId tiles =
        graph.createTexture(rhi::TextureDesc{.width = fog.extent.width,
                                             .height = fog.extent.height,
                                             .format = rhi::Format::R32Float,
                                             .usage = rhi::TextureUsage::Storage,
                                             .category = rhi::MemoryCategory::TransientTargets,
                                             .debugName = "fog_tiles"});
    auto tilesPass =
        graph.addPass("fog_tiles", rhi::QueueType::Graphics, [this, tiles](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.fogTiles);
            c.commands().pushConstants(
                gpu::FogParams{.frame = frameAddress,
                               .source = 0,
                               .history = 0,
                               .scattering = 0,
                               .historyValid = 0,
                               .tiles = storageSlot(c, tiles),
                               .depth = c.device().sampledIndex(c.texture(ids.depth)),
                               .sourceDirection = 0,
                               .historyDirection = 0,
                               .sourceIndirect = 0,
                               .historyIndirect = 0,
                               .sourceSoft = 0,
                               .historySoft = 0,
                               .cacheStaging = 0});
            c.commands().dispatch(fog.extent.width, fog.extent.height, 1);
        });
    tilesPass.read(ids.scene, rg::Access::StorageRead, kCompute);
    tilesPass.read(ids.depth, rg::Access::SampledRead, kCompute);
    tiles = tilesPass.write(tiles, rg::Access::StorageWrite, kCompute);

    auto inject = graph.addPass(
        "fog_inject", rhi::QueueType::Graphics,
        [this, tiles, historyValid, groupsX, groupsY](rg::PassContext& c) {
            const gpu::FogParams params{
                .frame = frameAddress,
                .source = storageSlot(c, ids.fogSource),
                .history = c.device().sampledIndex(c.texture(ids.fogHistory)),
                .scattering = 0,
                .historyValid = historyValid,
                .tiles = storageSlot(c, tiles),
                .depth = c.device().sampledIndex(c.texture(ids.depth)),
                .sourceDirection = storageSlot(c, ids.fogSourceDirection),
                .historyDirection = c.device().sampledIndex(c.texture(ids.fogHistoryDirection)),
                .sourceIndirect = storageSlot(c, ids.fogSourceIndirect),
                .historyIndirect = c.device().sampledIndex(c.texture(ids.fogHistoryIndirect)),
                .sourceSoft = storageSlot(c, ids.fogSourceSoft),
                .historySoft = c.device().sampledIndex(c.texture(ids.fogHistorySoft)),
                .cacheStaging = device->bufferAddress(c.buffer(ids.cacheStaging))};
            c.commands().bindPipeline(pipelines.fogInject);
            c.commands().pushConstants(params);
            c.commands().dispatch(groupsX, groupsY, gpu::kFroxelDepth);
            // Shares only the cache with the dispatch above, which both change by atomics.
            c.commands().bindPipeline(pipelines.fogCells);
            c.commands().pushConstants(params);
            c.commands().dispatch(gpu::kFogRequests / 64, 1, 1);
        });
    inject.read(ids.scene, rg::Access::StorageRead, kCompute);
    inject.read(ids.bsdfLuts, rg::Access::StorageRead, kCompute);
    inject.read(tiles, rg::Access::StorageRead, kCompute);
    inject.read(ids.depth, rg::Access::SampledRead, kCompute);
    inject.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
    inject.read(ids.tlasTransmissive, rg::Access::AccelerationStructureRead, kCompute);
    // Trains the cache's fog cells.
    ids.radianceCache = inject.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
    ids.cacheStaging = inject.write(ids.cacheStaging, rg::Access::StorageWrite, kCompute);
    readSky(inject);
    if (fog.sourceWritten[fog.parity]) {
        inject.read(ids.fogHistory, rg::Access::SampledRead, kCompute);
        inject.read(ids.fogHistoryDirection, rg::Access::SampledRead, kCompute);
        inject.read(ids.fogHistoryIndirect, rg::Access::SampledRead, kCompute);
        inject.read(ids.fogHistorySoft, rg::Access::SampledRead, kCompute);
    }
    ids.fogSource = inject.write(ids.fogSource, rg::Access::StorageWrite, kCompute);
    ids.fogSourceDirection =
        inject.write(ids.fogSourceDirection, rg::Access::StorageWrite, kCompute);
    ids.fogSourceSoft = inject.write(ids.fogSourceSoft, rg::Access::StorageWrite, kCompute);
    ids.fogSourceIndirect = inject.write(ids.fogSourceIndirect, rg::Access::StorageWrite, kCompute);

    auto integrate = graph.addPass(
        "fog_integrate", rhi::QueueType::Graphics, [this, groupsX, groupsY](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.fogIntegrate);
            c.commands().pushConstants(
                gpu::FogParams{.frame = frameAddress,
                               .source = storageSlot(c, ids.fogSourceSoft),
                               .history = 0,
                               .scattering = storageSlot(c, ids.fogScattering),
                               .historyValid = 0,
                               .tiles = 0,
                               .depth = 0,
                               .sourceDirection = 0,
                               .historyDirection = 0,
                               .sourceIndirect = 0,
                               .historyIndirect = 0,
                               .sourceSoft = 0,
                               .historySoft = 0,
                               .cacheStaging = 0});
            c.commands().dispatch(groupsX, groupsY, 1);
        });
    integrate.read(ids.scene, rg::Access::StorageRead, kCompute);
    integrate.read(ids.fogSourceSoft, rg::Access::StorageRead, kCompute);
    ids.fogScattering = integrate.write(ids.fogScattering, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareShaftMaps() {
    ids.shafts = {};
    if (fog.shaftSuns + fog.shaftMirrors == 0) {
        return;
    }
    constexpr std::uint64_t kSunTexels = std::uint64_t{gpu::kShaftSunTexels} * gpu::kShaftSunTexels;
    constexpr std::uint64_t kMirrorTexels =
        std::uint64_t{gpu::kShaftMirrorTexels} * gpu::kShaftMirrorTexels;
    ids.shafts = graph.createBuffer(rhi::BufferDesc{
        .size = ((fog.shaftSuns * kSunTexels) + (fog.shaftMirrors * kMirrorTexels)) *
                sizeof(gpu::ShaftTexel),
        .usage = rhi::BufferUsage::Storage,
        .category = rhi::MemoryCategory::TransientTargets,
        .debugName = "shaft_maps"});
    auto pass = graph.addPass("shaft_maps", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
        gpu::ShaftMapParams params{.frame = frameAddress,
                                   .texels = device->bufferAddress(c.buffer(ids.shafts)),
                                   .firstMap = 0};
        c.commands().bindPipeline(pipelines.shaftMap);
        if (fog.shaftSuns > 0) {
            c.commands().pushConstants(params);
            c.commands().dispatch(gpu::kShaftSunTexels / 8, gpu::kShaftSunTexels / 8,
                                  fog.shaftSuns);
        }
        if (fog.shaftMirrors > 0) {
            params.firstMap = fog.shaftSuns;
            c.commands().pushConstants(params);
            c.commands().dispatch(gpu::kShaftMirrorTexels / 8, gpu::kShaftMirrorTexels / 8,
                                  fog.shaftMirrors);
        }
    });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
    pass.read(ids.tlasTransmissive, rg::Access::AccelerationStructureRead, kCompute);
    ids.shafts = pass.write(ids.shafts, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::readFog(rg::PassBuilder& pass) const {
    if (!fog.active) {
        return;
    }
    pass.read(ids.fogSource, rg::Access::SampledRead, kCompute);
    pass.read(ids.fogSourceDirection, rg::Access::SampledRead, kCompute);
    pass.read(ids.fogSourceIndirect, rg::Access::SampledRead, kCompute);
    pass.read(ids.fogScattering, rg::Access::SampledRead, kCompute);
}

void Renderer::Impl::finishFog() {
    if (!fog.active) {
        return;
    }
    graph.exportTexture(ids.fogSource, kSampled);
    graph.exportTexture(ids.fogSourceDirection, kSampled);
    graph.exportTexture(ids.fogSourceIndirect, kSampled);
    graph.exportTexture(ids.fogScattering, kSampled);
    graph.exportTexture(ids.fogSourceSoft, kSampled);
    if (fog.sourceWritten[fog.parity]) {
        graph.exportTexture(ids.fogHistory, kSampled);
        graph.exportTexture(ids.fogHistoryDirection, kSampled);
        graph.exportTexture(ids.fogHistoryIndirect, kSampled);
        graph.exportTexture(ids.fogHistorySoft, kSampled);
    }
}

void Renderer::Impl::commitFog() {
    fog.historyValid = fog.active;
    if (!fog.active) {
        return;
    }
    fog.parity = 1 - fog.parity;
    fog.previousRange = fog.range;
    fog.sourceWritten[fog.parity] = true;
    fog.scatteringWritten = true;
}

} // namespace kagami::renderer

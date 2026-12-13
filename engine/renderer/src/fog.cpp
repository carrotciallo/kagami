// SPDX-License-Identifier: Apache-2.0
// Froxel volumetric fog (docs/rendering.md §4.5): Temporal and Mean frames with an active Fog run
// fog_inject (in-scattering per froxel, blended into the reprojected history) and fog_integrate
// (front-to-back accumulation) after the radiance cache update; the GI and specular rays take
// their segments' in-scattering from the source, and remodulate (dn_stabilize) and spatial apply
// the integrated volume to surfaces and the sky. Converge frames trace the fog in reference_pt.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kSampled{.access = rg::Access::SampledRead, .stages = kCompute};

[[nodiscard]] Result<rhi::TextureHandle> createVolume(rhi::Device& device, std::string_view name) {
    return device.createTexture(
        rhi::TextureDesc{.width = gpu::kFroxelWidth,
                         .height = gpu::kFroxelHeight,
                         .depth = gpu::kFroxelDepth,
                         .format = rhi::Format::Rgba16Float,
                         .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Storage,
                         .debugName = name});
}

} // namespace

Result<void> Renderer::Impl::prepareFog(bool enabled, bool reset, gpu::FrameConstants& constants) {
    fog.active = enabled;
    fog.historyValid = fog.historyValid && !reset;
    if (!enabled) {
        return {};
    }
    if (!fog.scattering.isValid()) {
        constexpr std::array<std::string_view, 2> kSourceNames{"fog_source_0", "fog_source_1"};
        for (std::size_t i = 0; i < fog.source.size(); ++i) {
            auto texture = createVolume(*device, kSourceNames.at(i));
            if (!texture) {
                return std::unexpected(texture.error());
            }
            fog.source.at(i) = *texture;
        }
        auto scattering = createVolume(*device, "fog_scattering");
        if (!scattering) {
            return std::unexpected(scattering.error());
        }
        fog.scattering = *scattering;
        auto clamp =
            device->createSampler(rhi::SamplerDesc{.addressU = rhi::AddressMode::ClampToEdge,
                                                   .addressV = rhi::AddressMode::ClampToEdge,
                                                   .addressW = rhi::AddressMode::ClampToEdge});
        if (!clamp) {
            return std::unexpected(clamp.error());
        }
        fog.sampler = *clamp;
    }
    constants.flags |= gpu::kFrameFroxelFog;
    constants.fogScattering = device->sampledIndex(fog.scattering);
    constants.fogSource = device->sampledIndex(fog.source[1 - fog.parity]);
    constants.fogSampler = device->samplerIndex(fog.sampler);
    return {};
}

void Renderer::Impl::destroyFog() const {
    for (const rhi::TextureHandle t : {fog.source[0], fog.source[1], fog.scattering}) {
        device->destroyTexture(t);
    }
    device->destroySampler(fog.sampler);
}

void Renderer::Impl::declareFog() {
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
    ids.fogScattering = import(fog.scattering, fog.scatteringWritten, "fog_scattering");
    const std::uint32_t historyValid = fog.historyValid ? 1U : 0U;

    auto inject = graph.addPass(
        "fog_inject", rhi::QueueType::Graphics, [this, historyValid](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.fogInject);
            c.commands().pushConstants(
                gpu::FogParams{.frame = frameAddress,
                               .source = storageSlot(c, ids.fogSource),
                               .history = c.device().sampledIndex(c.texture(ids.fogHistory)),
                               .scattering = 0,
                               .historyValid = historyValid});
            c.commands().dispatch((gpu::kFroxelWidth + 7) / 8, (gpu::kFroxelHeight + 7) / 8,
                                  gpu::kFroxelDepth);
        });
    inject.read(ids.scene, rg::Access::StorageRead, kCompute);
    inject.read(ids.bsdfLuts, rg::Access::StorageRead, kCompute);
    inject.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
    inject.read(ids.radianceCache, rg::Access::StorageRead, kCompute);
    readSky(inject);
    if (fog.sourceWritten[fog.parity]) {
        inject.read(ids.fogHistory, rg::Access::SampledRead, kCompute);
    }
    ids.fogSource = inject.write(ids.fogSource, rg::Access::StorageWrite, kCompute);

    auto integrate =
        graph.addPass("fog_integrate", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.fogIntegrate);
            c.commands().pushConstants(
                gpu::FogParams{.frame = frameAddress,
                               .source = storageSlot(c, ids.fogSource),
                               .history = 0,
                               .scattering = storageSlot(c, ids.fogScattering),
                               .historyValid = 0});
            c.commands().dispatch((gpu::kFroxelWidth + 7) / 8, (gpu::kFroxelHeight + 7) / 8, 1);
        });
    integrate.read(ids.scene, rg::Access::StorageRead, kCompute);
    integrate.read(ids.fogSource, rg::Access::StorageRead, kCompute);
    ids.fogScattering = integrate.write(ids.fogScattering, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::readFog(rg::PassBuilder& pass) const {
    if (!fog.active) {
        return;
    }
    pass.read(ids.fogSource, rg::Access::SampledRead, kCompute);
    pass.read(ids.fogScattering, rg::Access::SampledRead, kCompute);
}

void Renderer::Impl::finishFog() {
    if (!fog.active) {
        return;
    }
    graph.exportTexture(ids.fogSource, kSampled);
    graph.exportTexture(ids.fogScattering, kSampled);
    if (fog.sourceWritten[fog.parity]) {
        graph.exportTexture(ids.fogHistory, kSampled);
    }
}

void Renderer::Impl::commitFog() {
    fog.historyValid = fog.active;
    if (!fog.active) {
        return;
    }
    fog.parity = 1 - fog.parity;
    fog.sourceWritten[fog.parity] = true;
    fog.scatteringWritten = true;
}

} // namespace kagami::renderer

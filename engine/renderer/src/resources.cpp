// SPDX-License-Identifier: Apache-2.0
// Renderer resources: pipelines, images (cooked mip chains) and history textures. Images become
// resident through the passes declared in uploads.cpp; meshes.cpp holds the meshes.

#include "history_textures.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>
#include <kagami/rhi/spirv.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::renderer {
namespace {

constexpr std::uint64_t kSectionAlignment = 16;

/// Retires the reservoir buffers and resets their entries. Returns whether any was live.
bool retireReservoirs(rhi::Device& device, std::span<HistoryBuffer> di) {
    bool live = false;
    for (HistoryBuffer& entry : di) {
        live = live || entry.buffer.isValid();
        device.destroyBuffer(entry.buffer);
        entry = {};
    }
    return live;
}

} // namespace

Renderer::Impl::~Impl() {
    // Destruction retires each object once the GPU passed the work submitted so far.
    releaseUploads();
    device->destroyBuffer(blasScratch.buffer);
    device->destroyBuffer(posing.scratch.buffer);
    device->destroyBuffer(emitterTable.meshTable);
    for (const auto& [request, staging] : streaming.orphans) {
        device->destroyBuffer(staging);
    }
    for (const rhi::BufferHandle feedback : streaming.feedback) {
        device->destroyBuffer(feedback);
    }
    for (const Compaction& compaction : compactions) {
        device->destroyAccelerationStructure(compaction.source);
    }
    for (const StaticBatch& batch : staticBatches.batches) {
        if (batch.level.state != BlasState::Absent) {
            device->destroyAccelerationStructure(batch.level.handle);
        }
        device->destroyBuffer(batch.transforms);
    }
    meshes.forEach([this](MeshId, MeshResource& mesh) {
        for (const BlasLevel& level : mesh.blas) {
            if (level.state != BlasState::Absent) {
                device->destroyAccelerationStructure(level.handle);
            }
        }
        device->destroyBuffer(mesh.buffer);
        if (mesh.skin) {
            destroySkin(*mesh.skin);
        }
        if (mesh.paging) {
            device->destroyBuffer(mesh.paging->staged);
        }
    });
    images.forEach([this](ImageId, ImageResource& image) {
        device->destroyTexture(image.texture);
        for (const rhi::BufferHandle staged : image.staged) {
            device->destroyBuffer(staged);
        }
    });
    for (const FrameSlot& slot : slots) {
        device->destroyBuffer(slot.scene);
        device->destroyBuffer(slot.emitters);
        device->destroyBuffer(slot.drawSlots);
        device->destroyBuffer(slot.tasks);
        device->destroyBuffer(slot.cullStats);
        device->destroyBuffer(slot.readback);
        device->destroyBuffer(slot.instanceStaging);
        device->destroyBuffer(slot.instanceBuffer);
        device->destroyBuffer(slot.posed.palettes);
        device->destroyBuffer(slot.posed.vertices);
        device->destroyBuffer(slot.posed.positions);
        device->destroyAccelerationStructure(slot.tlas);
        device->destroyAccelerationStructure(slot.tlasTransmissive);
    }
    device->destroyBuffer(denoiserReadback);
    retireHistoryTextures(*device, history);
    retireReservoirs(*device, diHistory);
    for (auto& set : denoiser) {
        retireHistoryTextures(*device, set);
    }
    for (auto* set : {&taauHistory, &toonHistory, &translucentHistory, &translucentInstances,
                      &translucentAnchors, &translucentThrough}) {
        retireHistoryTextures(*device, *set);
    }
    retireHistoryTextures(*device, glassSamples);
    retireHistoryTextures(*device, specularSamples);
    retireFsr3History();
    device->destroyBuffer(translucentGain.buffer);
    device->destroyBuffer(radianceCache);
    device->destroyBuffer(cacheStaging);
    device->destroyBuffer(occlusion.visibility);
    for (const rhi::BufferHandle buffer : autoExposure.histograms) {
        device->destroyBuffer(buffer);
    }
    for (const AcesBuffer& entry : aces) {
        device->destroyBuffer(entry.buffer);
    }
    device->destroyBuffer(bsdfLuts);
    device->destroySampler(sampler);
    device->destroySampler(clampSampler);
    device->destroyTexture(presentUi.texture);
    device->destroyTexture(heldDisplay.texture);
    device->destroyTexture(held.texture);
    device->destroyTexture(heldRadiance.texture);
    device->destroyTexture(heldReference.texture);
    destroyAtmosphere();
    destroyFog();
    destroyAcoustics();
    for (const rhi::PipelineHandle p : pipelines.all()) {
        device->destroyPipeline(p);
    }
}

Result<void> Renderer::Impl::createPipelines(std::string_view shaderDirectory) {
    // The ones that a loading screen needs, before the others occupy every worker.
    const auto output = rhi::loadSpirv(shaderDirectory, "output");
    if (!output) {
        return std::unexpected(output.error());
    }
    for (const auto& [entry, pipeline] : {std::pair{"encodeMain", &pipelines.encode},
                                          std::pair{"composeMain", &pipelines.compose}}) {
        auto created = device->createComputePipeline(
            {.compute = {.spirv = *output, .entryPoint = entry}, .debugName = entry});
        if (!created) {
            return std::unexpected(created.error());
        }
        *pipeline = *created;
    }
    // Mesh pipeline stages come from single-entry modules: with several task-payload variables
    // in one module, NVIDIA's driver hands the mesh stage an empty payload (#148), and Intel's
    // Windows driver (32.0.101.9261 on Arc B580) crashes inside IGC on multi-entry modules (#231).
    auto meshOpaque = rhi::loadSpirv(shaderDirectory, "visbuffer_meshMain");
    if (!meshOpaque) {
        return std::unexpected(meshOpaque.error());
    }
    auto meshMasked = rhi::loadSpirv(shaderDirectory, "visbuffer_meshMaskedMain");
    if (!meshMasked) {
        return std::unexpected(meshMasked.error());
    }
    auto meshTranslucent = rhi::loadSpirv(shaderDirectory, "visbuffer_meshTranslucentMain");
    if (!meshTranslucent) {
        return std::unexpected(meshTranslucent.error());
    }
    auto fragmentOpaque = rhi::loadSpirv(shaderDirectory, "visbuffer_fragmentMain");
    if (!fragmentOpaque) {
        return std::unexpected(fragmentOpaque.error());
    }
    auto fragmentMasked = rhi::loadSpirv(shaderDirectory, "visbuffer_fragmentMaskedMain");
    if (!fragmentMasked) {
        return std::unexpected(fragmentMasked.error());
    }
    auto fragmentTranslucent = rhi::loadSpirv(shaderDirectory, "visbuffer_fragmentTranslucentMain");
    if (!fragmentTranslucent) {
        return std::unexpected(fragmentTranslucent.error());
    }
    constexpr std::array kVisFormats{rhi::Format::Rg32Uint};
    // Cull mode is dynamic: each draw sets it from its bucket (docs/rendering.md §8.1).
    const auto createVisBuffer = [&](std::span<const std::uint32_t> meshSpirv,
                                     std::string_view mesh,
                                     std::span<const std::uint32_t> fragmentSpirv,
                                     std::string_view fragment, std::string_view name) {
        return device->createMeshPipelineAsync(
            rhi::MeshPipelineDesc{.mesh = {.spirv = meshSpirv, .entryPoint = mesh},
                                  .fragment = {.spirv = fragmentSpirv, .entryPoint = fragment},
                                  .colorFormats = kVisFormats,
                                  .depthFormat = rhi::Format::D32Float,
                                  .dynamicCullMode = true,
                                  .depthTest = true,
                                  .depthWrite = true,
                                  .debugName = name});
    };
    auto opaque =
        createVisBuffer(*meshOpaque, "meshMain", *fragmentOpaque, "fragmentMain", "visbuffer");
    if (!opaque) {
        return std::unexpected(opaque.error());
    }
    pipelines.visbuffer = *opaque;
    auto masked = createVisBuffer(*meshMasked, "meshMaskedMain", *fragmentMasked,
                                  "fragmentMaskedMain", "visbuffer_masked");
    if (!masked) {
        return std::unexpected(masked.error());
    }
    pipelines.visbufferMasked = *masked;
    auto translucentSpirv = rhi::loadSpirv(shaderDirectory, "translucent");
    if (!translucentSpirv) {
        return std::unexpected(translucentSpirv.error());
    }
    // Premultiplied exposed radiance and the reactive mask (docs/rendering.md §9.1); depth is
    // tested against the opaque surfaces, not written.
    constexpr std::array kTranslucentFormats{rhi::Format::Rgba16Float, rhi::Format::R8Unorm};
    constexpr std::array kTranslucentBlend{rhi::ColorBlend::PremultipliedOver,
                                           rhi::ColorBlend::Max};
    auto translucent = device->createMeshPipelineAsync(rhi::MeshPipelineDesc{
        .mesh = {.spirv = *meshTranslucent, .entryPoint = "meshTranslucentMain"},
        .fragment = {.spirv = *translucentSpirv, .entryPoint = "translucentMain"},
        .colorFormats = kTranslucentFormats,
        .colorBlend = kTranslucentBlend,
        .depthFormat = rhi::Format::D32Float,
        .dynamicCullMode = true,
        .depthTest = true,
        .debugName = "translucent"});
    if (!translucent) {
        return std::unexpected(translucent.error());
    }
    pipelines.translucent = *translucent;
    // The nearest refracting surface's visibility; its depth joins the opaque depth, which the
    // forward pass then tests blended surfaces and particles against.
    constexpr std::array kPrepassFormats{rhi::Format::Rg32Uint, rhi::Format::Rg32Float};
    auto prepass = device->createMeshPipelineAsync(rhi::MeshPipelineDesc{
        .mesh = {.spirv = *meshTranslucent, .entryPoint = "meshTranslucentMain"},
        .fragment = {.spirv = *fragmentTranslucent, .entryPoint = "fragmentTranslucentMain"},
        .colorFormats = kPrepassFormats,
        .depthFormat = rhi::Format::D32Float,
        .dynamicCullMode = true,
        .depthTest = true,
        .depthWrite = true,
        .debugName = "translucent_prepass"});
    if (!prepass) {
        return std::unexpected(prepass.error());
    }
    pipelines.translucentPrepass = *prepass;
    auto particlesMesh = rhi::loadSpirv(shaderDirectory, "particles_particleMeshMain");
    if (!particlesMesh) {
        return std::unexpected(particlesMesh.error());
    }
    auto particlesFragment = rhi::loadSpirv(shaderDirectory, "particles_particleFragmentMain");
    if (!particlesFragment) {
        return std::unexpected(particlesFragment.error());
    }
    auto particles = device->createMeshPipelineAsync(rhi::MeshPipelineDesc{
        .mesh = {.spirv = *particlesMesh, .entryPoint = "particleMeshMain"},
        .fragment = {.spirv = *particlesFragment, .entryPoint = "particleFragmentMain"},
        .colorFormats = kTranslucentFormats,
        .colorBlend = kTranslucentBlend,
        .depthFormat = rhi::Format::D32Float,
        .depthTest = true,
        .debugName = "particles"});
    if (!particles) {
        return std::unexpected(particles.error());
    }
    pipelines.particles = *particles;

    struct ComputeEntry {
        std::string_view module;
        std::string_view entry;
        rhi::PipelineHandle* out;
    };
    const std::array entries{
        ComputeEntry{"skin", "skinMain", &pipelines.skin},
        ComputeEntry{"resolve", "resolveMain", &pipelines.resolve},
        ComputeEntry{"di_presample", "diPresampleMain", &pipelines.diPresample},
        ComputeEntry{"di_candidates_base", "diCandidatesMain", &pipelines.base.diCandidates},
        ComputeEntry{"di_candidates", "diCandidatesMain", &pipelines.extended.diCandidates},
        ComputeEntry{"di_reuse_base", "diReuseMain", &pipelines.base.diReuse},
        ComputeEntry{"di_reuse", "diReuseMain", &pipelines.extended.diReuse},
        ComputeEntry{"network_direct_base", "networkDirectMain", &pipelines.base.networkDirect},
        ComputeEntry{"network_direct", "networkDirectMain", &pipelines.extended.networkDirect},
        ComputeEntry{"network_direct_base", "networkDirectSmoothMain",
                     &pipelines.base.networkDirectSmooth},
        ComputeEntry{"network_direct", "networkDirectSmoothMain",
                     &pipelines.extended.networkDirectSmooth},
        ComputeEntry{"cache_base", "cacheUpdateMain", &pipelines.base.cacheUpdate},
        ComputeEntry{"cache", "cacheUpdateMain", &pipelines.extended.cacheUpdate},
        ComputeEntry{"cache", "cacheResolveMain", &pipelines.cacheResolve},
        ComputeEntry{"cache", "cacheUpdateGlassMain", &pipelines.cacheUpdateGlass},
        ComputeEntry{"gi_trace_base", "giTraceMain", &pipelines.base.giTrace},
        ComputeEntry{"gi_trace", "giTraceMain", &pipelines.extended.giTrace},
        ComputeEntry{"gi_trace", "giTraceGlassMain", &pipelines.giTraceGlass},
        ComputeEntry{"gi_trace_base", "giTraceSparseMain", &pipelines.base.giTraceSparse},
        ComputeEntry{"gi_trace", "giTraceSparseMain", &pipelines.extended.giTraceSparse},
        ComputeEntry{"gi_trace", "giTraceSparseGlassMain", &pipelines.giTraceSparseGlass},
        ComputeEntry{"gi_trace", "networkGiMain", &pipelines.networkGi},
        ComputeEntry{"gi_upsample_base", "giUpsampleMain", &pipelines.base.giUpsample},
        ComputeEntry{"gi_upsample", "giUpsampleMain", &pipelines.extended.giUpsample},
        ComputeEntry{"spec_trace_base", "specTraceMain", &pipelines.base.specTrace},
        ComputeEntry{"spec_trace", "specTraceMain", &pipelines.extended.specTrace},
        ComputeEntry{"subsurface", "subsurfaceMain", &pipelines.subsurface},
        ComputeEntry{"toon", "toonVisibilityMain", &pipelines.toonVisibility},
        ComputeEntry{"toon", "toonTemporalMain", &pipelines.toonTemporal},
        ComputeEntry{"toon", "toonShadeMain", &pipelines.toonShade},
        ComputeEntry{"denoise_dynamic", "dnDynamicMain", &pipelines.dnDynamic},
        ComputeEntry{"denoise_spread", "dnSpreadMain", &pipelines.dnSpread},
        ComputeEntry{"denoise", "dnGuideMain", &pipelines.dnGuide},
        ComputeEntry{"denoise", "dnTemporalMain", &pipelines.dnTemporal},
        ComputeEntry{"denoise_filter", "dnAtrousMain", &pipelines.dnAtrous},
        ComputeEntry{"denoise_filter", "dnAtrousWideMain", &pipelines.dnAtrousWide},
        ComputeEntry{"denoise_filter", "dnComposeMain", &pipelines.dnCompose},
        ComputeEntry{"denoise_filter", "dnComposeSparseMain", &pipelines.dnComposeSparse},
        ComputeEntry{"lighting_grid", "lightingInputsMain", &pipelines.lightingInputs},
        ComputeEntry{"lighting_grid", "glassGatherMain", &pipelines.glassGather},
        ComputeEntry{"lighting_grid", "specularGatherMain", &pipelines.specularGather},
        ComputeEntry{"lighting_grid", "translucentUpsampleMain", &pipelines.translucentUpsample},
        ComputeEntry{"accumulate", "accumulateMain", &pipelines.accumulate},
        ComputeEntry{"translucent", "translucentResolveMain", &pipelines.translucentResolve},
        ComputeEntry{"translucent", "networkGlassMain", &pipelines.networkGlass},
        ComputeEntry{"translucent", "networkReflectionMain", &pipelines.networkReflection},
        ComputeEntry{"translucent_denoise", "translucentTemporalMain",
                     &pipelines.translucentTemporal},
        ComputeEntry{"translucent_denoise", "translucentSpatialMain",
                     &pipelines.translucentSpatial},
        ComputeEntry{"translucent_denoise", "translucentGainMain", &pipelines.translucentGain},
        ComputeEntry{"vendor_upscale", "networkGuidesMain", &pipelines.networkGuides},
        ComputeEntry{"translucent_composite", "compositeMain", &pipelines.translucentComposite},
        ComputeEntry{"translucent_composite", "glassImageMain", &pipelines.glassImage},
        ComputeEntry{"spatial", "spatialMain", &pipelines.spatial},
        ComputeEntry{"taau", "taauMain", &pipelines.taau},
        ComputeEntry{"fsr3_upscale", "fsr3ClearMain", &pipelines.fsr3.clear},
        ComputeEntry{"fsr3_upscale", "fsr3InputsMain", &pipelines.fsr3.inputs},
        ComputeEntry{"fsr3_luma_pyramid", "fsr3LumaPyramidMain", &pipelines.fsr3.lumaPyramid},
        ComputeEntry{"fsr3_shading_pyramid", "fsr3ShadingPyramidMain",
                     &pipelines.fsr3.shadingPyramid},
        ComputeEntry{"fsr3_upscale", "fsr3ShadingMain", &pipelines.fsr3.shading},
        ComputeEntry{"fsr3_upscale", "fsr3ReactivityMain", &pipelines.fsr3.reactivity},
        ComputeEntry{"fsr3_upscale", "fsr3InstabilityMain", &pipelines.fsr3.instability},
        ComputeEntry{"fsr3_upscale", "fsr3AccumulateMain", &pipelines.fsr3.accumulate},
        ComputeEntry{"vendor_upscale", "vendorInputsMain", &pipelines.vendorInputs},
        ComputeEntry{"vendor_upscale", "vendorOutputMain", &pipelines.vendorOutput},
        ComputeEntry{"bloom", "bloomDownMain", &pipelines.bloomDown},
        ComputeEntry{"bloom", "bloomUpMain", &pipelines.bloomUp},
        ComputeEntry{"bloom", "bloomCompositeMain", &pipelines.bloomComposite},
        ComputeEntry{"bloom", "flareMain", &pipelines.flare},
        ComputeEntry{"bloom", "glareStreakMain", &pipelines.glareStreak},
        ComputeEntry{"bloom", "glareCompositeMain", &pipelines.glareComposite},
        ComputeEntry{"dof", "dofPrepareMain", &pipelines.dofPrepare},
        ComputeEntry{"dof", "dofTilesMain", &pipelines.dofTiles},
        ComputeEntry{"dof", "dofGatherMain", &pipelines.dofGather},
        ComputeEntry{"dof", "dofCompositeMain", &pipelines.dofComposite},
        ComputeEntry{"motion_blur", "motionPrepareMain", &pipelines.motionPrepare},
        ComputeEntry{"motion_blur", "motionTilesMain", &pipelines.motionTiles},
        ComputeEntry{"motion_blur", "motionBlurMain", &pipelines.motionBlur},
        ComputeEntry{"motion_blur", "motionResolveMain", &pipelines.motionResolve},
        ComputeEntry{"output", "drtMain", &pipelines.drt},
        ComputeEntry{"exposure", "histogramMain", &pipelines.exposure},
        ComputeEntry{"acoustics", "directMain", &pipelines.acousticsDirect},
        ComputeEntry{"acoustics", "pathsMain", &pipelines.acousticsPaths},
        ComputeEntry{"pick", "pickMain", &pipelines.pick},
#if !defined(KAGAMI_SHIPPING) || !KAGAMI_SHIPPING
        ComputeEntry{"solid", "solidMain", &pipelines.solid},
        ComputeEntry{"pick", "pickVisBufferMain", &pipelines.pickVisBuffer},
#endif
        ComputeEntry{"pick", "probeMain", &pipelines.probe},
        ComputeEntry{"bsdf_luts", "bsdfLutsMain", &pipelines.bsdfLuts},
        ComputeEntry{"reference_pt", "referenceMain", &pipelines.reference},
        ComputeEntry{"sky", "transmittanceMain", &pipelines.skyTransmittance},
        ComputeEntry{"sky", "multiScatteringMain", &pipelines.skyMultiScattering},
        ComputeEntry{"sky", "skyViewMain", &pipelines.skyView},
        ComputeEntry{"sky", "skyImportanceMain", &pipelines.skyImportance},
        ComputeEntry{"sky", "aerialPerspectiveMain", &pipelines.aerialPerspective},
        ComputeEntry{"instance_cull", "instanceCullMain", &pipelines.instanceCull},
        ComputeEntry{"meshlet_cull", "meshletCullMain", &pipelines.meshletCull},
        ComputeEntry{"hiz", "hizTilesMain", &pipelines.hizTiles},
        ComputeEntry{"hiz", "hizTopMain", &pipelines.hizTop},
        ComputeEntry{"light_shafts", "shaftMapMain", &pipelines.shaftMap},
        ComputeEntry{"froxel_fog", "fogTilesMain", &pipelines.fogTiles},
        ComputeEntry{"froxel_fog", "fogInjectMain", &pipelines.fogInject},
        ComputeEntry{"froxel_fog", "fogCellsMain", &pipelines.fogCells},
        ComputeEntry{"froxel_fog", "fogIntegrateMain", &pipelines.fogIntegrate},
        ComputeEntry{"tsnc_decode", "tsncDecodeMapsMain", &pipelines.tsncDecode},
        ComputeEntry{"tsnc_decode", "tsncMipDownsampleMain", &pipelines.tsncMipDownsample},
    };
    for (const ComputeEntry& e : entries) {
        auto spirv = rhi::loadSpirv(shaderDirectory, e.module);
        if (!spirv) {
            return std::unexpected(spirv.error());
        }
        auto pipeline = device->createComputePipelineAsync(rhi::ComputePipelineDesc{
            .compute = {.spirv = *spirv, .entryPoint = e.entry}, .debugName = e.entry});
        if (!pipeline) {
            return std::unexpected(pipeline.error());
        }
        *e.out = *pipeline;
    }
    return {};
}

Result<void> Renderer::Impl::waitPipelines() {
    if (pipelinesReady) {
        return {};
    }
    for (const rhi::PipelineHandle p : pipelines.all()) {
        if (auto r = device->waitPipeline(p); !r) {
            return r;
        }
    }
    pipelinesReady = true;
    return {};
}

Result<PipelineProgress> Renderer::Impl::pollPipelines() {
    const auto handles = pipelines.all();
    PipelineProgress progress{.total = static_cast<std::uint32_t>(handles.size())};
    if (pipelinesReady) {
        progress.ready = progress.total;
        return progress;
    }
    for (const rhi::PipelineHandle p : handles) {
        switch (device->pipelineStatus(p)) {
        case rhi::PipelineStatus::Pending:
            break;
        case rhi::PipelineStatus::Ready:
            ++progress.ready;
            break;
        case rhi::PipelineStatus::Failed:
            // Finished: returns the build's error without waiting.
            return std::unexpected(device->waitPipeline(p).error());
        }
    }
    pipelinesReady = progress.done();
    return progress;
}

Result<ImageId> Renderer::Impl::addImage(const ImageData& image) {
    const auto maxMips =
        static_cast<std::uint32_t>(std::bit_width(std::max(image.width, image.height)));
    const auto given = static_cast<std::uint32_t>(image.mips.size());
    const std::uint32_t levels = image.mipLevels == 0 ? given : image.mipLevels;
    if (image.width == 0 || image.height == 0 || given == 0 || levels > maxMips || given > levels ||
        maxMips > kMaxImageMips) {
        return makeError(ErrorCode::InvalidArgument,
                         "image needs a non-empty extent and mip chain: " +
                             std::string(image.name));
    }
    // docs/geometry.md §6.3: the given levels must include every level of 128 x 128 or smaller.
    const std::uint32_t top = levels - given;
    if (top > 0 && std::max(image.width >> (top - 1), image.height >> (top - 1)) <= 128) {
        return makeError(ErrorCode::InvalidArgument,
                         "a streamed image needs its whole mip tail: " + std::string(image.name));
    }
    const std::uint64_t block = rhi::blockExtent(image.format);
    PendingImage pending;
    std::uint64_t size = 0;
    for (std::uint32_t mip = 0; mip < given; ++mip) {
        const std::uint64_t columns =
            (std::max(image.width >> (top + mip), 1U) + block - 1) / block;
        const std::uint64_t rows = (std::max(image.height >> (top + mip), 1U) + block - 1) / block;
        if (image.mips[mip].size() != columns * rows * rhi::bytesPerTexel(image.format)) {
            return makeError(ErrorCode::InvalidArgument,
                             "image mip size does not match its format: " +
                                 std::string(image.name));
        }
        pending.uploads.push_back(PendingImage::Upload{.offset = size, .mip = mip});
        size = alignUp(size + image.mips[mip].size(), kSectionAlignment);
    }
    ImageResource resource{.top = top,
                           .tail = top,
                           .mipLevels = levels,
                           .width = image.width,
                           .height = image.height,
                           .format = image.format,
                           .name = std::string(image.name)};
    // Streamed images are copied into their replacements (TransferSrc).
    const rhi::TextureUsage usage =
        rhi::TextureUsage::Sampled | rhi::TextureUsage::TransferDst |
        (top > 0 ? rhi::TextureUsage::TransferSrc : rhi::TextureUsage::None);
    const auto descAt = [&](std::uint32_t level) {
        return rhi::TextureDesc{.width = std::max(image.width >> level, 1U),
                                .height = std::max(image.height >> level, 1U),
                                .mipLevels = levels - level,
                                .format = image.format,
                                .usage = usage,
                                .category = rhi::MemoryCategory::Textures,
                                .debugName = resource.name,
                                .concurrent = true};
    };
    if (resource.streamed()) {
        for (std::uint32_t level = 0; level <= top; ++level) {
            auto requirements = device->memoryRequirements(descAt(level));
            if (!requirements) {
                return std::unexpected(requirements.error());
            }
            resource.bytesAtTop.at(level) = requirements->size;
        }
    }
    auto texture = device->createTexture(descAt(top));
    if (!texture) {
        return std::unexpected(texture.error());
    }
    auto staging = createStaging(size, "image_staging");
    if (!staging) {
        device->destroyTexture(*texture);
        return std::unexpected(staging.error());
    }
    const std::span<std::byte> mapped = device->mappedBytes(*staging);
    for (PendingImage::Upload& upload : pending.uploads) {
        const std::vector<std::byte>& bytes = image.mips[upload.mip];
        std::memcpy(mapped.subspan(upload.offset).data(), bytes.data(), bytes.size());
        upload.staging = *staging;
    }
    resource.texture = *texture;
    resource.sampled = device->sampledIndex(*texture);
    resource.uploadPending = true;
    auto id = images.emplace(std::move(resource));
    if (!id) {
        device->destroyBuffer(*staging);
        device->destroyTexture(*texture);
        return std::unexpected(id.error());
    }
    const ImageResource& added = *images.get(*id);
    if (added.streamed()) {
        ++streaming.streamedImages;
        ownSlot(*id, added);
    }
    pending.image = *id;
    pending.stagings.push_back(*staging);
    pending.target = *texture;
    pendingImages.push_back(std::move(pending));
    return *id;
}

Result<void> Renderer::Impl::releaseExtentTargets() {
    graph.releaseTransients();
    retireHistoryTextures(*device, history);
    retireReservoirs(*device, diHistory);
    for (auto& set : denoiser) {
        retireHistoryTextures(*device, set);
    }
    for (auto* set : {&taauHistory, &toonHistory, &translucentHistory, &translucentInstances,
                      &translucentAnchors, &translucentThrough}) {
        retireHistoryTextures(*device, *set);
    }
    retireHistoryTextures(*device, glassSamples);
    retireHistoryTextures(*device, specularSamples);
    retireFsr3History();
    device->destroyTexture(held.texture);
    held = {};
    device->destroyTexture(heldDisplay.texture);
    heldDisplay = {};
    device->destroyTexture(heldRadiance.texture);
    heldRadiance = {};
    device->destroyTexture(heldReference.texture);
    heldReference = {};
    diHistoryValid = false;
    denoiserValid = false;
    taauValid = false;
    translucentValid = false;
    toonValid = false;
    targetExtents = {.internal = allocExtent, .native = nativeExtent, .lighting = lightingAlloc()};
    return device->waitIdle();
}

Result<void> Renderer::Impl::ensureHistory(platform::Extent extent, bool withDenoiser) {
    if (!diHistory[0].buffer.isValid()) {
        if (auto r = createReservoirHistory(extent); !r) {
            return r;
        }
    }
    // A mode switch releases the other mode's set before the new one is allocated, so it needs
    // one mode's targets (#119). Neither set carries over a switch: Mean
    // restarts its average and the denoiser resets after a non-Temporal frame.
    if (withDenoiser) {
        if (auto drained = drainRetired(*device, retireHistoryTextures(*device, history));
            !drained) {
            return drained;
        }
        return ensureDenoiser(extent);
    }
    bool retired = false;
    for (auto& set : denoiser) {
        retired = retireHistoryTextures(*device, set) || retired;
    }
    if (auto drained = drainRetired(*device, retired); !drained) {
        return drained;
    }
    if (history[0].texture.isValid()) {
        return {};
    }
    // The Mean and Converge accumulation history exists only once such a frame is rendered.
    auto next = allocateHistoryTextures<2>(*device, [&](std::size_t) {
        return rhi::TextureDesc{.width = extent.width,
                                .height = extent.height,
                                .format = rhi::Format::Rgba32Float,
                                // TransferSrc: Readback::Accumulated.
                                .usage =
                                    rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc,
                                .category = rhi::MemoryCategory::TransientTargets,
                                .debugName = "history"};
    });
    if (!next) {
        return std::unexpected(next.error());
    }
    history = *next;
    return {};
}

Result<void> Renderer::Impl::createReservoirHistory(platform::Extent extent) {
    diHistoryValid = false;
    decltype(diHistory) next{};
    for (HistoryBuffer& entry : next) {
        auto buffer = device->createBuffer(
            rhi::BufferDesc{.size = std::uint64_t{extent.width} * extent.height *
                                    (sizeof(gpu::DiHistory) + sizeof(gpu::DiBlockers)),
                            .usage = rhi::BufferUsage::Storage,
                            .category = rhi::MemoryCategory::TransientTargets,
                            .debugName = "di_history",
                            .concurrent = true}); // translucent_resolve (seenLight).
        if (!buffer) {
            retireReservoirs(*device, next);
            return std::unexpected(buffer.error());
        }
        entry.buffer = *buffer;
    }
    diHistory = next;
    return {};
}

Result<void> Renderer::Impl::reserveBuffer(rhi::BufferHandle& buffer, std::uint64_t& capacity,
                                           rhi::BufferDesc desc) const {
    if (capacity >= desc.size) {
        return {};
    }
    desc.size = std::max(desc.size, capacity * 2);
    device->destroyBuffer(buffer);
    auto created = device->createBuffer(desc);
    if (!created) {
        buffer = {};
        capacity = 0;
        return std::unexpected(created.error());
    }
    buffer = *created;
    capacity = desc.size;
    return {};
}

} // namespace kagami::renderer

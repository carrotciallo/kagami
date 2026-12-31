// SPDX-License-Identifier: Apache-2.0

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <variant>

namespace kagami::renderer {

bool solidViewSupported() noexcept {
#if defined(KAGAMI_SHIPPING) && KAGAMI_SHIPPING
    return false;
#else
    return true;
#endif
}

Renderer::Renderer(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Renderer::~Renderer() = default;

Result<std::unique_ptr<Renderer>> Renderer::create(rhi::Device& device, const RendererDesc& desc) {
    auto impl = std::make_unique<Impl>(device, desc.fogGrid);
    // Builds run on the device's job system while the caller uploads the scene; the first frame
    // waits for all of them, since Mirror-0 has no fallback to show while a pass is pending
    // (docs/rfc/0001-mirror-0-review.md).
    if (auto r = impl->createPipelines(desc.shaderDirectory); !r) {
        return std::unexpected(r.error());
    }
    auto sampler = device.createSampler(rhi::SamplerDesc{.maxAnisotropy = 8.0F});
    if (!sampler) {
        return std::unexpected(sampler.error());
    }
    impl->sampler = *sampler;
    auto clampSampler =
        device.createSampler(rhi::SamplerDesc{.addressU = rhi::AddressMode::ClampToEdge,
                                              .addressV = rhi::AddressMode::ClampToEdge,
                                              .addressW = rhi::AddressMode::ClampToEdge});
    if (!clampSampler) {
        return std::unexpected(clampSampler.error());
    }
    impl->clampSampler = *clampSampler;

    for (rhi::BufferHandle& histogram : impl->autoExposure.histograms) {
        auto buffer = device.createBuffer(rhi::BufferDesc{.size = detail::kExposureHistogramBytes,
                                                          .usage = rhi::BufferUsage::TransferDst,
                                                          .location = rhi::MemoryLocation::Readback,
                                                          .category = rhi::MemoryCategory::Staging,
                                                          .debugName = "exposure_histogram"});
        if (!buffer) {
            return std::unexpected(buffer.error());
        }
        histogram = *buffer;
    }
    auto luts = device.createBuffer(
        rhi::BufferDesc{.size = std::uint64_t{gpu::kBsdfLutFloats} * sizeof(float),
                        .usage = rhi::BufferUsage::Storage,
                        .location = rhi::MemoryLocation::Device,
                        .category = rhi::MemoryCategory::Textures,
                        .debugName = "bsdf_luts",
                        .concurrent = true});
    if (!luts) {
        return std::unexpected(luts.error());
    }
    impl->bsdfLuts = *luts;
    return std::unique_ptr<Renderer>(new Renderer(std::move(impl)));
}

Result<MeshId> Renderer::addMesh(const MeshData& mesh) {
    return impl_->addMesh(mesh);
}

Result<ImageId> Renderer::addImage(const ImageData& image) {
    return impl_->addImage(image);
}

Result<std::vector<ImageId>> Renderer::addNeuralTextureSet(const NeuralTextureSetDesc& set) {
    return impl_->addNeuralTextureSet(set);
}

namespace {

[[nodiscard]] std::uint32_t alphaModeBits(AlphaMode mode) {
    switch (mode) {
    case AlphaMode::Opaque:
        return 0U;
    case AlphaMode::Mask:
        return 1U;
    case AlphaMode::Blend:
        return 2U;
    }
    return 0U;
}

/// Bits of MaterialRecord::flags.
[[nodiscard]] std::uint32_t acousticBits(const MaterialDesc& m) {
    gpu::Acoustic acoustic = m.acoustic;
    if (acoustic == gpu::Acoustic::Auto) {
        acoustic = m.alphaMode == AlphaMode::Mask ? gpu::Acoustic::Foliage : gpu::Acoustic::Plaster;
        if (m.transmission > 0.0F || m.alphaMode == AlphaMode::Blend) {
            acoustic = gpu::Acoustic::Glass;
        }
    }
    return std::to_underlying(acoustic) << gpu::kMaterialAcousticShift;
}

// NaN fails every comparison, so it is rejected too.
[[nodiscard]] Result<void> validateRanges(const MaterialDesc& m) {
    if (!std::ranges::all_of(m.subsurfaceRadius, [](float r) { return r >= 0.0F && r < 1e3F; })) {
        return makeError(ErrorCode::InvalidArgument,
                         "material subsurfaceRadius must be finite and non-negative");
    }
    const bool slope = m.waveSlope >= 0.0F && m.waveSlope <= 1.0F;
    const bool length = m.waveLength >= kMinWaveLength && m.waveLength <= kMaxWaveLength;
    if (!slope || !length) {
        return makeError(ErrorCode::InvalidArgument,
                         "material waveSlope must be in [0, 1] and waveLength in [0.01, 100] m");
    }
    return {};
}

} // namespace

Result<Renderer::Impl::MaterialGpu> makeMaterial(const Renderer::Impl& impl,
                                                 const MaterialDesc& m) {
    if (auto valid = validateRanges(m); !valid) {
        return std::unexpected(valid.error());
    }
    const ToonDesc toon = m.toon.value_or(ToonDesc{});
    auto toonGpu = toonRecord(toon);
    if (!toonGpu) {
        return std::unexpected(toonGpu.error());
    }
    const auto* face = std::get_if<ToonFace>(&toon.model);
    const auto* hair = std::get_if<ToonHair>(&toon.model);
    const auto slot = [&impl](ImageId id) -> Result<std::uint32_t> {
        if (!id.isValid()) {
            return 0U;
        }
        const ImageResource* image = impl.images.get(id);
        if (image == nullptr) {
            return makeError(ErrorCode::InvalidArgument, "material names an unknown image");
        }
        return image->sampled;
    };
    const std::array images{m.baseColor,
                            m.normal,
                            m.metalRough,
                            m.emissiveImage,
                            m.transmissionImage,
                            m.thicknessImage,
                            m.clearcoatImage,
                            m.clearcoatRoughnessImage,
                            m.clearcoatNormalImage,
                            m.sheenColorImage,
                            m.sheenRoughnessImage,
                            m.anisotropyImage,
                            m.iridescenceImage,
                            m.iridescenceThicknessImage,
                            m.diffuseTransmissionImage,
                            m.diffuseTransmissionColorImage,
                            toon.shadeMultiply,
                            toon.shadingShiftImage,
                            toon.rimMultiply,
                            toon.shadowMask,
                            face != nullptr ? face->sdf : ImageId{},
                            hair != nullptr ? hair->shiftImage : ImageId{}};
    std::array<std::uint32_t, images.size()> slots{};
    for (std::size_t i = 0; i < images.size(); ++i) {
        auto bound = slot(images.at(i));
        if (!bound) {
            return std::unexpected(bound.error());
        }
        slots.at(i) = *bound;
    }
    const auto [baseColor, normal, metalRough, emissive, transmission, thickness, clearcoat,
                clearcoatRoughness, clearcoatNormal, sheenColor, sheenRoughness, anisotropy,
                iridescence, iridescenceThickness, diffuseTransmission, diffuseTransmissionColor,
                shadeMultiply, shadingShift, rimMultiply, shadowMask, faceSdf, highlightShift] =
        slots;
    toonGpu->shadeMultiplyTexture = shadeMultiply;
    toonGpu->shadingShiftTexture = shadingShift;
    toonGpu->rimMultiplyTexture = rimMultiply;
    toonGpu->shadowMaskTexture = shadowMask;
    toonGpu->faceTexture = faceSdf;
    toonGpu->highlightShiftTexture = highlightShift;
    const gpu::MaterialExtension extension{
        .specularColor = {m.specularColor[0], m.specularColor[1], m.specularColor[2]},
        .ior = m.ior,
        .attenuationColor = {m.attenuationColor[0], m.attenuationColor[1], m.attenuationColor[2]},
        .attenuationDistance = m.attenuationDistance,
        .transmission = m.transmission,
        .thickness = m.thickness,
        .dispersion = m.dispersion,
        .transmissionTexture = transmission,
        .thicknessTexture = thickness,
        .clearcoat = m.clearcoat,
        .clearcoatRoughness = m.clearcoatRoughness,
        .clearcoatNormalScale = m.clearcoatNormalScale,
        .clearcoatTexture = clearcoat,
        .clearcoatRoughnessTexture = clearcoatRoughness,
        .clearcoatNormalTexture = clearcoatNormal,
        .sheenColor = {m.sheenColor[0], m.sheenColor[1], m.sheenColor[2]},
        .sheenRoughness = m.sheenRoughness,
        .sheenColorTexture = sheenColor,
        .sheenRoughnessTexture = sheenRoughness,
        .anisotropyStrength = m.anisotropyStrength,
        .anisotropyRotation = m.anisotropyRotation,
        .anisotropyTexture = anisotropy,
        .iridescence = m.iridescence,
        .iridescenceIor = m.iridescenceIor,
        .iridescenceThicknessMin = m.iridescenceThicknessMin,
        .iridescenceThicknessMax = m.iridescenceThicknessMax,
        .iridescenceTexture = iridescence,
        .iridescenceThicknessTexture = iridescenceThickness,
        .diffuseTransmission = m.diffuseTransmission,
        .diffuseTransmissionColor = {m.diffuseTransmissionColor[0], m.diffuseTransmissionColor[1],
                                     m.diffuseTransmissionColor[2]},
        .diffuseTransmissionTexture = diffuseTransmission,
        .diffuseTransmissionColorTexture = diffuseTransmissionColor,
        .subsurfaceRadius = {m.subsurfaceRadius[0], m.subsurfaceRadius[1], m.subsurfaceRadius[2]},
        .waveSlope = m.waveSlope,
        .waveLength = m.waveLength};
    const bool layered = m.clearcoat > 0.0F || m.sheenColor != std::array{0.0F, 0.0F, 0.0F} ||
                         m.anisotropyStrength > 0.0F || m.iridescence > 0.0F ||
                         m.diffuseTransmission > 0.0F;
    const bool surface = m.transmission <= 0.0F && m.alphaMode != AlphaMode::Blend;
    const bool toonShaded = m.toon.has_value() && surface;
    // Subsurface scattering would spread the key light that the toon model shades.
    const bool subsurface =
        m.subsurfaceRadius != std::array{0.0F, 0.0F, 0.0F} && surface && !toonShaded;
    const bool hasExtension = m.specularColor != std::array{1.0F, 1.0F, 1.0F} || m.ior != 1.5F ||
                              m.transmission > 0.0F || m.dispersion > 0.0F || layered ||
                              subsurface || m.waveSlope > 0.0F;
    const auto cutoff =
        static_cast<std::uint32_t>(std::lround(std::clamp(m.alphaCutoff, 0.0F, 1.0F) * 65535.0F));
    const std::uint32_t flags =
        alphaModeBits(m.alphaMode) | (m.doubleSided ? gpu::kMaterialDoubleSided : 0U) |
        (hasExtension ? gpu::kMaterialExtension : 0U) |
        (m.transmission > 0.0F ? gpu::kMaterialTransmission : 0U) |
        (subsurface ? gpu::kMaterialSubsurface : 0U) | (toonShaded ? gpu::kMaterialToon : 0U) |
        (toonShaded && m.toon->throughHair > 0.0F ? gpu::kMaterialThroughHair : 0U) |
        acousticBits(m) | (cutoff << 16U);
    return Renderer::Impl::MaterialGpu{
        .record = {.baseColorFactor = {m.baseColorFactor[0], m.baseColorFactor[1],
                                       m.baseColorFactor[2], m.baseColorFactor[3]},
                   .emissive = {m.emissive[0], m.emissive[1], m.emissive[2]},
                   .metallic = m.metallic,
                   .roughness = m.roughness,
                   .normalScale = m.normalScale,
                   .baseColorTexture = baseColor,
                   .normalTexture = normal,
                   .metalRoughTexture = metalRough,
                   .emissiveTexture = emissive,
                   .sampler = impl.device->samplerIndex(impl.sampler),
                   .specular = m.specular,
                   .flags = flags},
        .extension = extension,
        .toon = *toonGpu,
        .images = images,
        .desc = m};
}

Result<MaterialId> Renderer::addMaterial(const MaterialDesc& m) {
    auto material = makeMaterial(*impl_, m);
    if (!material) {
        return std::unexpected(material.error());
    }
    auto id = impl_->materials.emplace(*material);
    if (id) {
        impl_->materialCount = std::max(impl_->materialCount, id->index() + 1);
        impl_->scratchMaterials.resize(impl_->materialCount);
        impl_->scratchMaterialExtensions.resize(impl_->materialCount);
        impl_->scratchMaterials[id->index()] = material->record;
        impl_->scratchMaterialExtensions[id->index()] = material->extension;
    }
    return id;
}

Result<void> Renderer::updateMaterial(MaterialId id, const MaterialDesc& m) {
    Impl::MaterialGpu* existing = impl_->materials.get(id);
    if (existing == nullptr) {
        return makeError(ErrorCode::NotFound, "unknown material");
    }
    auto material = makeMaterial(*impl_, m);
    if (!material) {
        return std::unexpected(material.error());
    }
    *existing = *material;
    impl_->scratchMaterials[id.index()] = material->record;
    impl_->scratchMaterialExtensions[id.index()] = material->extension;
    return {};
}

bool Renderer::isMirror(MaterialId id) const {
    return impl_->isMirror(id);
}

Result<void> Renderer::removeMaterial(MaterialId id) {
    // Each frame copies the material tables, so the frames in flight keep theirs.
    if (!impl_->materials.remove(id)) {
        return makeError(ErrorCode::NotFound, "unknown material");
    }
    impl_->scratchMaterials[id.index()] = {};
    impl_->scratchMaterialExtensions[id.index()] = {};
    return {};
}

void Renderer::setFogGrid(FogGrid grid) {
    impl_->setFogGrid(grid);
}

Result<void> Renderer::removeMesh(MeshId id) {
    Impl& r = *impl_;
    MeshResource* mesh = r.meshes.get(id);
    if (mesh == nullptr) {
        return makeError(ErrorCode::NotFound, "unknown mesh");
    }
    std::erase(r.meshOrder, id);
    r.dropBatchesOf(id);
    std::erase_if(r.pendingBlas, [id](const Renderer::Impl::BlasRef& b) { return b.mesh == id; });
    std::erase_if(r.pendingBuffers, [&r, id](const PendingBuffer& p) {
        if (p.mesh != id) {
            return false;
        }
        r.releasePendingBuffer(p);
        return true;
    });
    // A compaction declared by a failed frame still holds the uncompacted source.
    std::erase_if(r.compactions, [&r, id](const Renderer::Impl::Compaction& c) {
        if (c.blas.mesh != id) {
            return false;
        }
        r.device->destroyAccelerationStructure(c.source);
        return true;
    });
    for (const BlasLevel& level : mesh->blas) {
        if (level.state != BlasState::Absent) {
            r.device->destroyAccelerationStructure(level.handle);
        }
    }
    if (mesh->paging) {
        const MeshPage request{.mesh = id, .bytes = mesh->paging->pageBytes};
        std::erase(r.streaming.requests, ResidencyRequest{request});
        if (mesh->paging->reading != 0) {
            // The read still writes its staging: it goes when the runtime commits it.
            r.streaming.orphans.emplace_back(request, mesh->paging->staged);
        } else {
            r.device->destroyBuffer(mesh->paging->staged);
        }
    }
    if (mesh->skin) {
        r.destroySkin(*mesh->skin);
    }
    r.device->destroyBuffer(mesh->buffer);
    r.meshes.remove(id);
    return {};
}

Result<void> Renderer::removeImage(ImageId id) {
    Impl& r = *impl_;
    const ImageResource* image = r.images.get(id);
    if (image == nullptr) {
        return makeError(ErrorCode::NotFound, "unknown image");
    }
    bool sampled = false;
    r.materials.forEach([&](MaterialId, const Impl::MaterialGpu& m) {
        sampled = sampled || std::ranges::contains(m.images, id);
    });
    if (sampled) {
        return makeError(ErrorCode::InvalidArgument, "a material still samples the image");
    }
    std::erase_if(r.pendingImages, [&r, id](const PendingImage& p) {
        if (p.image != id) {
            return false;
        }
        r.releasePendingImage(p);
        return true;
    });
    r.cancelPendingNeuralImage(id);
    // Reads in flight still write their staging: it goes when the runtime commits them.
    for (std::uint32_t mip = 0; mip < image->staged.size(); ++mip) {
        if ((image->reading & (1U << mip)) != 0) {
            r.streaming.orphans.emplace_back(
                ImageMip{.image = id, .mip = mip, .bytes = levelBytes(*image, mip)},
                image->staged.at(mip));
        } else {
            r.device->destroyBuffer(image->staged.at(mip));
        }
    }
    std::erase_if(r.streaming.requests, [id](const ResidencyRequest& request) {
        const auto* level = std::get_if<ImageMip>(&request);
        return level != nullptr && level->image == id;
    });
    if (image->streamed()) {
        --r.streaming.streamedImages;
    }
    r.device->destroyTexture(image->texture);
    r.images.remove(id);
    return {};
}

std::span<const ResidencyRequest> Renderer::residencyRequests() const {
    return impl_->streaming.requests;
}

Result<std::span<std::byte>> Renderer::stagingFor(const ResidencyRequest& request) {
    return impl_->stagingFor(request);
}

void Renderer::commitResidency(const ResidencyRequest& request, bool filled) {
    impl_->commitResidency(request, filled);
}

std::uint32_t Renderer::triangleCount(MeshId mesh) const {
    const MeshResource* resource = impl_->meshes.get(mesh);
    return resource != nullptr ? resource->triangleCount : 0;
}

Result<PipelineProgress> Renderer::pipelineProgress() {
    return impl_->pollPipelines();
}

Result<void> Renderer::renderFrame(const FrameDesc& frame, const FrameTarget& target) {
    switch (target.scene) {
    case SceneMode::ShowHeld:
    case SceneMode::None:
        return impl_->renderOverlay(target);
    case SceneMode::Render:
    case SceneMode::RenderAndHold:
        break;
    }
    // A held display is obsolete as soon as 3D resumes. Retire it before fitting the
    // next frame's targets to the memory budget.
    if (impl_->heldDisplay.texture.isValid()) {
        impl_->device->destroyTexture(impl_->heldDisplay.texture);
        impl_->heldDisplay = {};
    }
    if (impl_->menuShown || (impl_->wasSolid && !isSolidView(frame.view))) {
        // Nothing of the frames before the menu or solid view is reprojected
        // (docs/ui.md §2.3, RFC 0006 §3.8).
        FrameDesc restart = frame;
        restart.resetHistory = true;
        return impl_->renderFrame(restart, target);
    }
    return impl_->renderFrame(frame, target);
}

Result<FrameReadback> Renderer::readback() {
    return impl_->takeReadback();
}

bool Renderer::upscalerAvailable(Upscaler upscaler) const {
    const auto vendor = vendorOf(upscaler);
    return !vendor || impl_->device->upscalerAvailable(*vendor);
}

GpuStats Renderer::stats() const {
    const auto timings = impl_->graph.passTimings();
    const auto& resolution = impl_->dynamicResolution;
    const std::span samples(resolution.sampleFrames.data(), resolution.samples);
    // The solid view picks no tiers for the instances that it has gathered.
    const std::size_t tiered = impl_->wasSolid ? 0 : impl_->instanceCount;
    std::vector<std::uint8_t> blasLods;
    blasLods.reserve(tiered);
    for (const RtTier& tier : std::span(impl_->rtTiers).first(tiered)) {
        blasLods.push_back(tier.resident ? static_cast<std::uint8_t>(tier.lod) : kNotInTlas);
    }
    return GpuStats{.passes = {timings.begin(), timings.end()},
                    .memory = impl_->device->memoryStats(),
                    .triangles = impl_->lastTriangles,
                    .drawnMeshlets = impl_->occlusion.drawnMeshlets,
                    .blasLods = std::move(blasLods),
                    .textures = impl_->streaming.textures,
                    .geometry = impl_->streaming.geometry,
                    .accelerationStructures = impl_->streaming.accelerationStructures,
                    .skinning = impl_->posing.stats,
                    .internalExtent = impl_->prevInternalExtent,
                    .ev100 = impl_->autoExposure.frameEv100,
                    .scaleSampleFrames = {samples.begin(), samples.end()},
                    .usedSolidView = impl_->lastUsedSolidView,
                    .builtAccelerationStructures = impl_->lastBuiltAccelerationStructures,
                    .tracedRays = impl_->lastTracedRays};
}

std::optional<Renderer::FrameSpan> Renderer::frameSpan() const noexcept {
    const auto passes = impl_->graph.passTimings();
    if (passes.empty()) {
        return std::nullopt;
    }
    auto earliest = passes.front().begin;
    auto latest = passes.front().end;
    for (const auto& p : passes) {
        earliest = std::min(earliest, p.begin);
        latest = std::max(latest, p.end);
    }
    if (latest < earliest) {
        return std::nullopt;
    }
    return FrameSpan{impl_->graph.passTimingsFrame(), latest - earliest};
}

void Renderer::collectFrameTimings() {
    impl_->graph.collectFrameTimings();
}

} // namespace kagami::renderer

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

namespace kagami::renderer {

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
                        .debugName = "bsdf_luts"});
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

} // namespace

Result<Renderer::Impl::MaterialGpu> makeMaterial(const Renderer::Impl& impl,
                                                 const MaterialDesc& m) {
    // NaN fails both comparisons, so it is rejected too.
    if (!std::ranges::all_of(m.subsurfaceRadius, [](float r) { return r >= 0.0F && r < 1e3F; })) {
        return makeError(ErrorCode::InvalidArgument,
                         "material subsurfaceRadius must be finite and non-negative");
    }
    const ToonDesc toon = m.toon.value_or(ToonDesc{});
    const bool finite = std::ranges::all_of(
        std::array{toon.shadeColor[0], toon.shadeColor[1], toon.shadeColor[2], toon.shadingShift,
                   toon.shadingToony, toon.shadingShiftTextureScale, toon.rimColor[0],
                   toon.rimColor[1], toon.rimColor[2], toon.rimLightingMix, toon.rimFresnelPower,
                   toon.rimLift},
        [](float v) { return std::isfinite(v); });
    if (!finite || toon.shadingToony < 0.0F || toon.shadingToony > 1.0F ||
        toon.rimFresnelPower < 0.0F) {
        return makeError(ErrorCode::InvalidArgument,
                         "toon parameters must be finite, shadingToony in [0, 1] and "
                         "rimFresnelPower non-negative");
    }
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
                            toon.shadowMask};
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
                shadeMultiply, shadingShift, rimMultiply, shadowMask] = slots;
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
        .subsurfaceRadius = {m.subsurfaceRadius[0], m.subsurfaceRadius[1], m.subsurfaceRadius[2]}};
    const bool layered = m.clearcoat > 0.0F || m.sheenColor != std::array{0.0F, 0.0F, 0.0F} ||
                         m.anisotropyStrength > 0.0F || m.iridescence > 0.0F ||
                         m.diffuseTransmission > 0.0F;
    const bool surface = m.transmission <= 0.0F && m.alphaMode != AlphaMode::Blend;
    const bool toonShaded = m.toon.has_value() && surface;
    // Subsurface scattering would spread the key light that the toon model shades.
    const bool subsurface =
        m.subsurfaceRadius != std::array{0.0F, 0.0F, 0.0F} && surface && !toonShaded;
    const bool hasExtension = m.specularColor != std::array{1.0F, 1.0F, 1.0F} || m.ior != 1.5F ||
                              m.transmission > 0.0F || m.dispersion > 0.0F || layered || subsurface;
    const auto cutoff =
        static_cast<std::uint32_t>(std::lround(std::clamp(m.alphaCutoff, 0.0F, 1.0F) * 65535.0F));
    const std::uint32_t flags = alphaModeBits(m.alphaMode) |
                                (m.doubleSided ? gpu::kMaterialDoubleSided : 0U) |
                                (hasExtension ? gpu::kMaterialExtension : 0U) |
                                (m.transmission > 0.0F ? gpu::kMaterialTransmission : 0U) |
                                (subsurface ? gpu::kMaterialSubsurface : 0U) |
                                (toonShaded ? gpu::kMaterialToon : 0U) | (cutoff << 16U);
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
        .toon = {.shadeColor = {toon.shadeColor[0], toon.shadeColor[1], toon.shadeColor[2]},
                 .shadingShift = toon.shadingShift,
                 .shadingToony = toon.shadingToony,
                 .shadingShiftTextureScale = toon.shadingShiftTextureScale,
                 .rimColor = {toon.rimColor[0], toon.rimColor[1], toon.rimColor[2]},
                 .rimLightingMix = toon.rimLightingMix,
                 .rimFresnelPower = toon.rimFresnelPower,
                 .rimLift = toon.rimLift,
                 .shadeMultiplyTexture = shadeMultiply,
                 .shadingShiftTexture = shadingShift,
                 .rimMultiplyTexture = rimMultiply,
                 .shadowMaskTexture = shadowMask},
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
        ++impl_->materialCount;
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
    return {};
}

Result<void> Renderer::removeMesh(MeshId id) {
    Impl& r = *impl_;
    MeshResource* mesh = r.meshes.get(id);
    if (mesh == nullptr) {
        return makeError(ErrorCode::NotFound, "unknown mesh");
    }
    std::erase(r.meshOrder, id);
    std::erase_if(r.pendingBlas, [id](const Renderer::Impl::BlasRef& b) { return b.mesh == id; });
    const auto upload = std::ranges::find(r.pendingBuffers, mesh->buffer, &PendingBuffer::target);
    if (upload != r.pendingBuffers.end()) {
        r.releasePendingBuffer(*upload);
        r.pendingBuffers.erase(upload);
    }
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

Result<bool> Renderer::pipelinesReady() {
    return impl_->pollPipelines();
}

Result<void> Renderer::renderFrame(const FrameDesc& frame, const FrameTarget& target) {
    if (!target.scene3d) {
        return impl_->renderMenu(target);
    }
    if (impl_->menuShown) {
        // Nothing of the frames before the menu is reprojected (docs/ui.md §2.3).
        FrameDesc restart = frame;
        restart.resetHistory = true;
        return impl_->renderFrame(restart, target);
    }
    return impl_->renderFrame(frame, target);
}

Result<FrameReadback> Renderer::readback() {
    return impl_->takeReadback();
}

bool Renderer::rayReconstructionActive() const noexcept {
    return impl_->rrActive;
}

GpuStats Renderer::stats() const {
    const auto timings = impl_->graph.passTimings();
    const auto& resolution = impl_->dynamicResolution;
    const std::span samples(resolution.sampleFrames.data(), resolution.samples);
    std::vector<std::uint8_t> blasLods;
    blasLods.reserve(impl_->instanceCount);
    for (const RtTier& tier : std::span(impl_->rtTiers).first(impl_->instanceCount)) {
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
                    .internalExtent = impl_->prevInternalExtent,
                    .ev100 = impl_->autoExposure.frameEv100,
                    .scaleSampleFrames = {samples.begin(), samples.end()}};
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

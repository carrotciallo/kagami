// SPDX-License-Identifier: Apache-2.0

#include "aces.hpp"
#include "renderer_impl.hpp"

#include <kagami/core/color.hpp>
#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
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

    // Display limits of the two outputs (Charter §11.3): SDR 100 cd/m² Rec.709, HDR10
    // 1000 cd/m² Rec.2020.
    const std::array<gpu::AcesParams, 2> params{detail::makeAcesParams(100.0, color::kRec709),
                                                detail::makeAcesParams(1000.0, color::kRec2020)};
    for (std::size_t i = 0; i < params.size(); ++i) {
        auto buffer = device.createBuffer(rhi::BufferDesc{.size = sizeof(gpu::AcesParams),
                                                          .usage = rhi::BufferUsage::Storage,
                                                          .location = rhi::MemoryLocation::Upload,
                                                          .category = rhi::MemoryCategory::Staging,
                                                          .debugName = "aces_params"});
        if (!buffer) {
            return std::unexpected(buffer.error());
        }
        impl->aces[i] = *buffer;
        std::memcpy(device.mappedBytes(*buffer).data(), &params[i], sizeof(gpu::AcesParams));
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

[[nodiscard]] Result<Renderer::Impl::MaterialGpu> makeMaterial(const Renderer::Impl& impl,
                                                               const MaterialDesc& m) {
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
                            m.diffuseTransmissionColorImage};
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
                iridescence, iridescenceThickness, diffuseTransmission, diffuseTransmissionColor] =
        slots;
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
        .diffuseTransmissionColorTexture = diffuseTransmissionColor};
    const bool layered = m.clearcoat > 0.0F || m.sheenColor != std::array{0.0F, 0.0F, 0.0F} ||
                         m.anisotropyStrength > 0.0F || m.iridescence > 0.0F ||
                         m.diffuseTransmission > 0.0F;
    const bool hasExtension = m.specularColor != std::array{1.0F, 1.0F, 1.0F} || m.ior != 1.5F ||
                              m.transmission > 0.0F || m.dispersion > 0.0F || layered;
    const auto cutoff =
        static_cast<std::uint32_t>(std::lround(std::clamp(m.alphaCutoff, 0.0F, 1.0F) * 65535.0F));
    const std::uint32_t flags =
        alphaModeBits(m.alphaMode) | (m.doubleSided ? gpu::kMaterialDoubleSided : 0U) |
        (hasExtension ? gpu::kMaterialExtension : 0U) |
        (m.transmission > 0.0F ? gpu::kMaterialTransmission : 0U) | (cutoff << 16U);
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
        .extension = extension};
}

} // namespace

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

std::uint32_t Renderer::triangleCount(MeshId mesh) const {
    const MeshResource* resource = impl_->meshes.get(mesh);
    return resource != nullptr ? resource->triangleCount : 0;
}

Result<void> Renderer::renderFrame(const FrameDesc& frame, const FrameTarget& target) {
    return impl_->renderFrame(frame, target);
}

Result<FrameReadback> Renderer::readback() {
    return impl_->takeReadback();
}

GpuStats Renderer::stats() const {
    const auto timings = impl_->graph.passTimings();
    const auto& resolution = impl_->dynamicResolution;
    const std::span samples(resolution.sampleFrames.data(), resolution.samples);
    return GpuStats{.passes = {timings.begin(), timings.end()},
                    .memory = impl_->device->memoryStats(),
                    .triangles = impl_->lastTriangles,
                    .internalExtent = impl_->prevInternalExtent,
                    .scaleSampleFrames = {samples.begin(), samples.end()}};
}

} // namespace kagami::renderer

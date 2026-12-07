// SPDX-License-Identifier: Apache-2.0

#include "aces.hpp"
#include "renderer_impl.hpp"

#include <kagami/core/color.hpp>
#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>

#include <cstring>
#include <memory>
#include <utility>

namespace kagami::renderer {

Renderer::Renderer(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Renderer::~Renderer() = default;

Result<std::unique_ptr<Renderer>> Renderer::create(rhi::Device& device, const RendererDesc& desc) {
    auto impl = std::make_unique<Impl>(device);
    // Pipelines are compiled before the first frame: Mirror-0 has no fallback to show while a
    // pass is pending (docs/rfc/0001-mirror-0-review.md).
    if (auto r = impl->createPipelines(desc.shaderDirectory); !r) {
        return std::unexpected(r.error());
    }
    auto sampler = device.createSampler(rhi::SamplerDesc{.maxAnisotropy = 8.0F});
    if (!sampler) {
        return std::unexpected(sampler.error());
    }
    impl->sampler = *sampler;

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
    return std::unique_ptr<Renderer>(new Renderer(std::move(impl)));
}

Result<MeshId> Renderer::addMesh(const MeshData& mesh) {
    return impl_->addMesh(mesh);
}

Result<ImageId> Renderer::addImage(const ImageData& image) {
    return impl_->addImage(image);
}

Result<MaterialId> Renderer::addMaterial(const MaterialDesc& m) {
    const auto slot = [this](ImageId id) -> Result<std::uint32_t> {
        if (!id.isValid()) {
            return 0U;
        }
        const ImageResource* image = impl_->images.get(id);
        if (image == nullptr) {
            return makeError(ErrorCode::InvalidArgument, "material names an unknown image");
        }
        return image->sampled;
    };
    const auto baseColor = slot(m.baseColor);
    const auto normal = slot(m.normal);
    const auto metalRough = slot(m.metalRough);
    const auto emissive = slot(m.emissiveImage);
    for (const auto* r : {&baseColor, &normal, &metalRough, &emissive}) {
        if (!*r) {
            return std::unexpected(r->error());
        }
    }
    auto id = impl_->materials.emplace(
        gpu::MaterialRecord{.baseColorFactor = {m.baseColorFactor[0], m.baseColorFactor[1],
                                                m.baseColorFactor[2], m.baseColorFactor[3]},
                            .emissive = {m.emissive[0], m.emissive[1], m.emissive[2]},
                            .metallic = m.metallic,
                            .roughness = m.roughness,
                            .normalScale = m.normalScale,
                            .baseColorTexture = *baseColor,
                            .normalTexture = *normal,
                            .metalRoughTexture = *metalRough,
                            .emissiveTexture = *emissive,
                            .sampler = impl_->device->samplerIndex(impl_->sampler),
                            .specular = m.specular});
    if (id) {
        ++impl_->materialCount;
    }
    return id;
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
    return GpuStats{.passes = {timings.begin(), timings.end()},
                    .memory = impl_->device->memoryStats(),
                    .triangles = impl_->lastTriangles};
}

} // namespace kagami::renderer

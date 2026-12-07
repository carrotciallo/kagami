// SPDX-License-Identifier: Apache-2.0
// Renderer resources: pipelines, meshes (meshlets + BLAS) and images (CPU mip chain). They
// become resident through the passes declared in uploads.cpp.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>

#include <meshoptimizer.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace kagami::renderer {
namespace {

constexpr std::uint64_t kSectionAlignment = 16;

[[nodiscard]] constexpr std::uint64_t alignUp(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

[[nodiscard]] Result<std::vector<std::uint32_t>> loadSpirv(std::string_view directory,
                                                           std::string_view name) {
    const std::string path = std::string(directory) + "/" + std::string(name) + ".spv";
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return makeError(ErrorCode::NotFound, "cannot open shader " + path);
    }
    const auto size = static_cast<std::size_t>(file.tellg());
    if (size == 0 || size % sizeof(std::uint32_t) != 0) {
        return makeError(ErrorCode::Io, "malformed SPIR-V " + path);
    }
    std::vector<std::uint32_t> words(size / sizeof(std::uint32_t));
    file.seekg(0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): byte view of the word buffer.
    file.read(reinterpret_cast<char*>(words.data()), static_cast<std::streamsize>(size));
    if (!file) {
        return makeError(ErrorCode::Io, "cannot read shader " + path);
    }
    return words;
}

/// sRGB-encoded byte -> linear, and back (mip generation filters in linear light).
[[nodiscard]] float srgbToLinear(std::uint8_t value) {
    const float c = static_cast<float>(value) / 255.0F;
    return c <= 0.04045F ? c / 12.92F : std::pow((c + 0.055F) / 1.055F, 2.4F);
}

[[nodiscard]] std::uint8_t linearToSrgb(float value) {
    const float c = std::clamp(value, 0.0F, 1.0F);
    const float s = c <= 0.0031308F ? c * 12.92F : (1.055F * std::pow(c, 1.0F / 2.4F)) - 0.055F;
    return static_cast<std::uint8_t>(std::lround(s * 255.0F));
}

/// Per-channel decode to linear [0, 1]: sRGB transfer for color channels of sRGB images.
struct TexelCodec {
    bool srgb = false;
    std::array<float, 256> decode{};

    explicit TexelCodec(bool isSrgb) : srgb(isSrgb) {
        for (std::uint32_t i = 0; i < decode.size(); ++i) {
            decode[i] =
                srgb ? srgbToLinear(static_cast<std::uint8_t>(i)) : static_cast<float>(i) / 255.0F;
        }
    }
    [[nodiscard]] float toLinear(std::uint8_t v, std::uint32_t channel) const {
        return channel == 3 ? static_cast<float>(v) / 255.0F : decode[v];
    }
    [[nodiscard]] std::uint8_t fromLinear(float v, std::uint32_t channel) const {
        if (srgb && channel != 3) {
            return linearToSrgb(v);
        }
        return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0F, 1.0F) * 255.0F));
    }
};

/// One 2x2 box-filter step of an RGBA8 image (odd edges clamp).
[[nodiscard]] std::vector<std::uint8_t> downsample(const std::vector<std::uint8_t>& src,
                                                   std::uint32_t w, std::uint32_t h,
                                                   const TexelCodec& codec) {
    const std::uint32_t nw = std::max(w / 2, 1U);
    const std::uint32_t nh = std::max(h / 2, 1U);
    std::vector<std::uint8_t> dst(std::size_t{nw} * nh * 4);
    for (std::uint32_t y = 0; y < nh; ++y) {
        for (std::uint32_t x = 0; x < nw; ++x) {
            const std::size_t x0 = 2 * std::size_t{x};
            const std::size_t y0 = 2 * std::size_t{y};
            const std::size_t x1 = std::min<std::size_t>(x0 + 1, w - 1);
            const std::size_t y1 = std::min<std::size_t>(y0 + 1, h - 1);
            const std::array<std::size_t, 4> taps{(y0 * w) + x0, (y0 * w) + x1, (y1 * w) + x0,
                                                  (y1 * w) + x1};
            for (std::uint32_t c = 0; c < 4; ++c) {
                float sum = 0.0F;
                for (const std::size_t tap : taps) {
                    sum += codec.toLinear(src[(tap * 4) + c], c);
                }
                dst[(((std::size_t{y} * nw) + x) * 4) + c] = codec.fromLinear(sum * 0.25F, c);
            }
        }
    }
    return dst;
}

/// Builds the full mip chain of an RGBA8 image.
[[nodiscard]] std::vector<std::vector<std::uint8_t>> buildMips(const ImageData& image) {
    const TexelCodec codec(image.encoding == ImageEncoding::Srgb);
    std::vector<std::vector<std::uint8_t>> mips;
    std::vector<std::uint8_t>& top = mips.emplace_back(image.rgba8.size());
    std::memcpy(top.data(), image.rgba8.data(), image.rgba8.size());
    std::uint32_t w = image.width;
    std::uint32_t h = image.height;
    while (w > 1 || h > 1) {
        mips.push_back(downsample(mips.back(), w, h, codec));
        w = std::max(w / 2, 1U);
        h = std::max(h / 2, 1U);
    }
    return mips;
}

[[nodiscard]] Result<rhi::BufferHandle> createStaging(rhi::Device& device, std::uint64_t size,
                                                      std::string_view name) {
    return device.createBuffer(rhi::BufferDesc{.size = size,
                                               .usage = rhi::BufferUsage::TransferSrc,
                                               .location = rhi::MemoryLocation::Upload,
                                               .category = rhi::MemoryCategory::Staging,
                                               .debugName = name});
}

} // namespace

Renderer::Impl::~Impl() {
    // Destruction retires each object once the GPU passed the work submitted so far.
    for (const PendingBuffer& p : pendingBuffers) {
        device->destroyBuffer(p.staging);
    }
    for (const PendingImage& p : pendingImages) {
        device->destroyBuffer(p.staging);
    }
    meshes.forEach([this](MeshId, MeshResource& mesh) {
        device->destroyAccelerationStructure(mesh.blas);
        device->destroyBuffer(mesh.buffer);
    });
    images.forEach(
        [this](ImageId, ImageResource& image) { device->destroyTexture(image.texture); });
    for (const FrameSlot& slot : slots) {
        device->destroyBuffer(slot.scene);
        device->destroyBuffer(slot.readback);
        device->destroyBuffer(slot.instanceStaging);
        device->destroyBuffer(slot.instanceBuffer);
        device->destroyAccelerationStructure(slot.tlas);
    }
    for (std::size_t i = 0; i < history.size(); ++i) {
        device->destroyTexture(history[i].texture);
        device->destroyTexture(distance[i].texture);
    }
    for (const rhi::BufferHandle buffer : aces) {
        device->destroyBuffer(buffer);
    }
    device->destroySampler(sampler);
    for (const rhi::PipelineHandle p : {pipelines.visbuffer, pipelines.resolve, pipelines.direct,
                                        pipelines.indirect, pipelines.accumulate, pipelines.spatial,
                                        pipelines.drt, pipelines.encode, pipelines.pick}) {
        device->destroyPipeline(p);
    }
}

Result<void> Renderer::Impl::createPipelines(std::string_view shaderDirectory) {
    auto visbuffer = loadSpirv(shaderDirectory, "visbuffer");
    if (!visbuffer) {
        return std::unexpected(visbuffer.error());
    }
    constexpr std::array kVisFormats{rhi::Format::Rg32Uint, rhi::Format::Rg32Float,
                                     rhi::Format::R8Unorm};
    auto mesh = device->createMeshPipeline(
        rhi::MeshPipelineDesc{.task = {.spirv = *visbuffer, .entryPoint = "taskMain"},
                              .mesh = {.spirv = *visbuffer, .entryPoint = "meshMain"},
                              .fragment = {.spirv = *visbuffer, .entryPoint = "fragmentMain"},
                              .colorFormats = kVisFormats,
                              .depthFormat = rhi::Format::D32Float,
                              .cullMode = rhi::CullMode::Back,
                              .depthTest = true,
                              .depthWrite = true,
                              .debugName = "visbuffer"});
    if (!mesh) {
        return std::unexpected(mesh.error());
    }
    pipelines.visbuffer = *mesh;

    struct ComputeEntry {
        std::string_view module;
        std::string_view entry;
        rhi::PipelineHandle* out;
    };
    const std::array entries{
        ComputeEntry{"resolve", "resolveMain", &pipelines.resolve},
        ComputeEntry{"direct", "directMain", &pipelines.direct},
        ComputeEntry{"indirect", "indirectMain", &pipelines.indirect},
        ComputeEntry{"accumulate", "accumulateMain", &pipelines.accumulate},
        ComputeEntry{"spatial", "spatialMain", &pipelines.spatial},
        ComputeEntry{"output", "drtMain", &pipelines.drt},
        ComputeEntry{"output", "encodeMain", &pipelines.encode},
        ComputeEntry{"pick", "pickMain", &pipelines.pick},
    };
    for (const ComputeEntry& e : entries) {
        auto spirv = loadSpirv(shaderDirectory, e.module);
        if (!spirv) {
            return std::unexpected(spirv.error());
        }
        auto pipeline = device->createComputePipeline(rhi::ComputePipelineDesc{
            .compute = {.spirv = *spirv, .entryPoint = e.entry}, .debugName = e.entry});
        if (!pipeline) {
            return std::unexpected(pipeline.error());
        }
        *e.out = *pipeline;
    }
    return {};
}

Result<MeshId> Renderer::Impl::addMesh(const MeshData& data) {
    const std::size_t indexCount = data.indices.size();
    if (indexCount == 0 || indexCount % 3 != 0 || data.vertices.empty()) {
        return makeError(ErrorCode::InvalidArgument,
                         "mesh needs a non-empty triangle list: " + std::string(data.name));
    }
    if (std::ranges::any_of(data.indices,
                            [&](std::uint32_t i) { return i >= data.vertices.size(); })) {
        return makeError(ErrorCode::InvalidArgument,
                         "mesh index out of range: " + std::string(data.name));
    }

    const float* positions = &data.vertices[0].position.x;
    const std::size_t bound =
        meshopt_buildMeshletsBound(indexCount, gpu::kMeshletMaxVertices, gpu::kMeshletMaxTriangles);
    std::vector<meshopt_Meshlet> meshlets(bound);
    std::vector<std::uint32_t> meshletVertices(indexCount);
    std::vector<std::uint8_t> meshletTriangles(indexCount);
    const std::size_t meshletCount = meshopt_buildMeshlets(
        meshlets.data(), meshletVertices.data(), meshletTriangles.data(), data.indices.data(),
        indexCount, positions, data.vertices.size(), sizeof(gpu::MeshVertex),
        gpu::kMeshletMaxVertices, gpu::kMeshletMaxTriangles, 0.25F);
    meshlets.resize(meshletCount);

    std::vector<gpu::Meshlet> gpuMeshlets;
    std::vector<std::uint32_t> packedTriangles;
    gpuMeshlets.reserve(meshletCount);
    for (const meshopt_Meshlet& m : meshlets) {
        meshopt_optimizeMeshlet(&meshletVertices[m.vertex_offset],
                                &meshletTriangles[m.triangle_offset], m.triangle_count,
                                m.vertex_count);
        const meshopt_Bounds b = meshopt_computeMeshletBounds(
            &meshletVertices[m.vertex_offset], &meshletTriangles[m.triangle_offset],
            m.triangle_count, positions, data.vertices.size(), sizeof(gpu::MeshVertex));
        gpuMeshlets.push_back(
            gpu::Meshlet{.center = {b.center[0], b.center[1], b.center[2]},
                         .radius = b.radius,
                         .coneApex = {b.cone_apex[0], b.cone_apex[1], b.cone_apex[2]},
                         .coneCutoff = b.cone_cutoff,
                         .coneAxis = {b.cone_axis[0], b.cone_axis[1], b.cone_axis[2]},
                         .vertexOffset = m.vertex_offset,
                         .triangleOffset = static_cast<std::uint32_t>(packedTriangles.size()),
                         .vertexCount = m.vertex_count,
                         .triangleCount = m.triangle_count,
                         .padding = 0});
        for (std::uint32_t t = 0; t < m.triangle_count; ++t) {
            const std::size_t first = std::size_t{m.triangle_offset} + (3 * std::size_t{t});
            packedTriangles.push_back(std::uint32_t{meshletTriangles[first]} |
                                      (std::uint32_t{meshletTriangles[first + 1]} << 8U) |
                                      (std::uint32_t{meshletTriangles[first + 2]} << 16U));
        }
    }
    const meshopt_Meshlet& last = meshlets.back();
    meshletVertices.resize(std::size_t{last.vertex_offset} + last.vertex_count);

    // One buffer: vertices | indices | meshlets | meshlet vertices | meshlet triangles.
    const std::array<std::span<const std::byte>, 5> sections{
        std::as_bytes(data.vertices), std::as_bytes(data.indices),
        std::as_bytes(std::span(gpuMeshlets)), std::as_bytes(std::span(meshletVertices)),
        std::as_bytes(std::span(packedTriangles))};
    std::array<std::uint64_t, 5> offsets{};
    std::uint64_t size = 0;
    for (std::size_t i = 0; i < sections.size(); ++i) {
        offsets[i] = size;
        size = alignUp(size + sections[i].size(), kSectionAlignment);
    }

    MeshResource mesh;
    mesh.name = data.name;
    auto buffer = device->createBuffer(
        rhi::BufferDesc{.size = size,
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst |
                                 rhi::BufferUsage::AccelerationStructureInput,
                        .category = rhi::MemoryCategory::Geometry,
                        .debugName = mesh.name});
    if (!buffer) {
        return std::unexpected(buffer.error());
    }
    mesh.buffer = *buffer;
    auto staging = createStaging(*device, size, "mesh_staging");
    if (!staging) {
        device->destroyBuffer(mesh.buffer);
        return std::unexpected(staging.error());
    }
    const std::span<std::byte> mapped = device->mappedBytes(*staging);
    for (std::size_t i = 0; i < sections.size(); ++i) {
        std::memcpy(mapped.subspan(offsets[i]).data(), sections[i].data(), sections[i].size());
    }

    const std::uint64_t base = device->bufferAddress(mesh.buffer);
    mesh.triangleCount = static_cast<std::uint32_t>(indexCount / 3);
    mesh.meshletCount = static_cast<std::uint32_t>(meshletCount);
    mesh.record = gpu::MeshRecord{.vertices = base + offsets[0],
                                  .indices = base + offsets[1],
                                  .meshlets = base + offsets[2],
                                  .meshletVertices = base + offsets[3],
                                  .meshletTriangles = base + offsets[4],
                                  .meshletCount = mesh.meshletCount,
                                  .triangleCount = mesh.triangleCount};
    mesh.triangles =
        rhi::BlasTriangles{.vertexBuffer = mesh.buffer,
                           .vertexOffset = offsets[0],
                           .vertexCount = static_cast<std::uint32_t>(data.vertices.size()),
                           .vertexStride = sizeof(gpu::MeshVertex),
                           .indexBuffer = mesh.buffer,
                           .indexOffset = offsets[1],
                           .triangleCount = mesh.triangleCount};
    auto blas = device->createBlas(
        rhi::BlasDesc{.geometries = std::span(&mesh.triangles, 1), .debugName = mesh.name});
    if (!blas) {
        device->destroyBuffer(*staging);
        device->destroyBuffer(mesh.buffer);
        return std::unexpected(blas.error());
    }
    mesh.blas = *blas;
    const rhi::BufferHandle target = mesh.buffer;
    auto id = meshes.emplace(std::move(mesh));
    if (!id) {
        device->destroyAccelerationStructure(*blas);
        device->destroyBuffer(*staging);
        device->destroyBuffer(target);
        return std::unexpected(id.error());
    }
    meshOrder.push_back(*id);
    pendingBuffers.push_back(PendingBuffer{.staging = *staging, .target = target, .size = size});
    pendingBlas.push_back(*id);
    return *id;
}

Result<ImageId> Renderer::Impl::addImage(const ImageData& image) {
    if (image.width == 0 || image.height == 0 ||
        image.rgba8.size() != std::size_t{image.width} * image.height * 4) {
        return makeError(ErrorCode::InvalidArgument,
                         "image needs width * height RGBA8 texels: " + std::string(image.name));
    }
    const std::vector<std::vector<std::uint8_t>> mips = buildMips(image);
    PendingImage pending;
    std::uint64_t size = 0;
    for (const auto& mip : mips) {
        pending.mipOffsets.push_back(size);
        size = alignUp(size + mip.size(), kSectionAlignment);
    }
    auto texture = device->createTexture(
        rhi::TextureDesc{.width = image.width,
                         .height = image.height,
                         .mipLevels = static_cast<std::uint32_t>(mips.size()),
                         .format = image.encoding == ImageEncoding::Srgb ? rhi::Format::Rgba8Srgb
                                                                         : rhi::Format::Rgba8Unorm,
                         .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::TransferDst,
                         .category = rhi::MemoryCategory::Textures,
                         .debugName = image.name});
    if (!texture) {
        return std::unexpected(texture.error());
    }
    auto staging = createStaging(*device, size, "image_staging");
    if (!staging) {
        device->destroyTexture(*texture);
        return std::unexpected(staging.error());
    }
    const std::span<std::byte> mapped = device->mappedBytes(*staging);
    for (std::size_t i = 0; i < mips.size(); ++i) {
        std::memcpy(mapped.subspan(pending.mipOffsets[i]).data(), mips[i].data(), mips[i].size());
    }
    auto id = images.emplace(
        ImageResource{.texture = *texture, .sampled = device->sampledIndex(*texture)});
    if (!id) {
        device->destroyBuffer(*staging);
        device->destroyTexture(*texture);
        return std::unexpected(id.error());
    }
    pending.staging = *staging;
    pending.target = *texture;
    pendingImages.push_back(std::move(pending));
    return *id;
}

} // namespace kagami::renderer

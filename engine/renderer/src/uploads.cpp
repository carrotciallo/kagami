// SPDX-License-Identifier: Apache-2.0
// Upload, BLAS-build and publish passes that make meshes and images added since the last frame
// resident before this frame's first shader read.

#include "renderer_impl.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace kagami::renderer {
namespace {

constexpr auto kAllShaders = rg::ShaderStages::Task | rg::ShaderStages::Mesh |
                             rg::ShaderStages::Fragment | rg::ShaderStages::Compute;

[[nodiscard]] constexpr std::uint64_t alignUp(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

struct UploadIds {
    std::vector<rg::BufferId> buffers;   ///< Parallel to Impl::pendingBuffers.
    std::vector<rg::TextureId> textures; ///< Parallel to Impl::pendingImages.
};

[[nodiscard]] UploadIds declareCopies(Renderer::Impl& r, rg::RenderGraph& graph) {
    UploadIds ids;
    if (r.pendingBuffers.empty() && r.pendingImages.empty()) {
        return ids;
    }
    std::vector<rg::BufferId> stagings;
    for (const PendingBuffer& p : r.pendingBuffers) {
        stagings.push_back(graph.importBuffer(p.staging, rg::ImportDesc{.name = "staging"}));
        ids.buffers.push_back(graph.importBuffer(p.target, rg::ImportDesc{.name = "mesh"}));
    }
    for (const PendingImage& p : r.pendingImages) {
        stagings.push_back(graph.importBuffer(p.staging, rg::ImportDesc{.name = "staging"}));
        ids.textures.push_back(graph.importTexture(p.target, rg::ImportDesc{.name = "image"}));
    }
    auto pass = graph.addPass("upload", rhi::QueueType::Graphics, [&r](rg::PassContext& c) {
        for (const PendingBuffer& p : r.pendingBuffers) {
            c.commands().copyBuffer(p.staging, 0, p.target, 0, p.size);
        }
        for (const PendingImage& p : r.pendingImages) {
            for (std::uint32_t mip = 0; mip < p.mipOffsets.size(); ++mip) {
                c.commands().copyBufferToTexture(p.staging, p.mipOffsets[mip], p.target, mip);
            }
        }
    });
    for (const rg::BufferId staging : stagings) {
        pass.read(staging, rg::Access::TransferSrc);
    }
    for (rg::BufferId& b : ids.buffers) {
        b = pass.write(b, rg::Access::TransferDst);
    }
    for (rg::TextureId& t : ids.textures) {
        t = pass.write(t, rg::Access::TransferDst);
    }
    return ids;
}

/// The meshes whose BLAS this frame builds.
[[nodiscard]] std::span<const MeshId> pendingBlas(const Renderer::Impl& r) {
    return std::span(r.meshOrder).subspan(r.builtBlas);
}

void declareBlasBuilds(Renderer::Impl& r, rg::RenderGraph& graph,
                       std::span<const rg::BufferId> buffers,
                       std::span<rg::AccelerationStructureId> structures) {
    const std::uint64_t alignment = r.device->accelerationStructureScratchAlignment();
    std::uint64_t scratchSize = 0;
    for (const MeshId id : pendingBlas(r)) {
        const auto sizes = r.device->accelerationStructureSizes(r.meshes.get(id)->blas);
        scratchSize = alignUp(scratchSize + sizes.buildScratch, alignment);
    }
    const rg::BufferId scratchId =
        graph.createBuffer(rhi::BufferDesc{.size = scratchSize,
                                           .usage = rhi::BufferUsage::AccelerationStructureScratch,
                                           .category = rhi::MemoryCategory::AccelerationStructures,
                                           .debugName = "blas_scratch"});
    auto pass = graph.addPass(
        "build_blas", rhi::QueueType::Graphics, [&r, alignment, scratchId](rg::PassContext& c) {
            const rhi::BufferHandle scratch = c.buffer(scratchId);
            std::uint64_t offset = 0;
            for (const MeshId id : pendingBlas(r)) {
                const MeshResource& mesh = *r.meshes.get(id);
                c.commands().buildBlas(mesh.blas, std::span(&mesh.triangles, 1),
                                       rhi::BuildMode::Build, scratch, offset);
                const auto sizes = r.device->accelerationStructureSizes(mesh.blas);
                offset = alignUp(offset + sizes.buildScratch, alignment);
            }
        });
    for (const rg::BufferId b : buffers) {
        pass.read(b, rg::Access::AccelerationStructureBuildInput);
    }
    (void)pass.write(scratchId, rg::Access::AccelerationStructureScratch);
    for (std::size_t i = r.builtBlas; i < structures.size(); ++i) {
        structures[i] = pass.write(structures[i], rg::Access::AccelerationStructureWrite);
    }
}

/// Orders the uploads before every later shader read of this and following frames: shaders
/// reach meshes and images through device addresses and bindless slots, not graph declarations.
void declarePublish(rg::RenderGraph& graph, const UploadIds& ids) {
    if (ids.buffers.empty() && ids.textures.empty()) {
        return;
    }
    auto pass = graph.addPass("publish_uploads", rhi::QueueType::Graphics, [](rg::PassContext&) {});
    pass.sideEffect();
    for (const rg::BufferId b : ids.buffers) {
        pass.read(b, rg::Access::StorageRead, kAllShaders);
        graph.exportBuffer(
            b, rg::ResourceState{.access = rg::Access::StorageRead, .stages = kAllShaders});
    }
    // Bindless images are sampled from every stage: masked VisBuffer and particles in Fragment,
    // light profiles and gobos in particle Mesh shading, lighting in Compute (#96 A03).
    for (const rg::TextureId t : ids.textures) {
        pass.read(t, rg::Access::SampledRead, kAllShaders);
        graph.exportTexture(
            t, rg::ResourceState{.access = rg::Access::SampledRead, .stages = kAllShaders});
    }
}

} // namespace

std::span<const rg::AccelerationStructureId>
Renderer::Impl::declareUploads(rg::RenderGraph& uploadsGraph) {
    const UploadIds uploads = declareCopies(*this, uploadsGraph);
    // Every BLAS is read by this frame's TLAS build; new ones are built first.
    scratchBlas.clear();
    for (std::size_t i = 0; i < meshOrder.size(); ++i) {
        const rg::ResourceState state =
            i >= builtBlas ? rg::ResourceState{}
                           : rg::ResourceState{.access = rg::Access::AccelerationStructureBuildRead,
                                               .queue = rhi::QueueType::AsyncCompute};
        scratchBlas.push_back(uploadsGraph.importAccelerationStructure(
            meshes.get(meshOrder[i])->blas, rg::ImportDesc{.state = state, .name = "blas"}));
    }
    if (builtBlas < meshOrder.size()) {
        declareBlasBuilds(*this, uploadsGraph, uploads.buffers, scratchBlas);
    }
    declarePublish(uploadsGraph, uploads);
    return scratchBlas;
}

Result<void> Renderer::Impl::flushUploads() {
    if (auto frame = device->beginFrame(); !frame) {
        return frame;
    }
    {
        rg::RenderGraph uploadGraph(device);
        const auto blas = declareUploads(uploadGraph);
        // The next rendered frame reads the built BLAS on async compute, just like an ordinary
        // frame. Export also keeps these builds live without a TLAS pass in the upload graph.
        for (const auto id : blas.subspan(builtBlas)) {
            uploadGraph.exportAccelerationStructure(
                id, {.access = rg::Access::AccelerationStructureBuildRead,
                     .queue = rhi::QueueType::AsyncCompute});
        }
        if (auto submitted = uploadGraph.execute(); !submitted) {
            return submitted;
        }
        retireUploads();
    } // Retire the upload-only scratch along with the staging allocations.
    return device->waitIdle();
}

void Renderer::Impl::retireUploads() {
    for (const PendingBuffer& p : pendingBuffers) {
        device->destroyBuffer(p.staging);
    }
    for (const PendingImage& p : pendingImages) {
        device->destroyBuffer(p.staging);
    }
    pendingBuffers.clear();
    pendingImages.clear();
    builtBlas = meshOrder.size();
}

Result<rhi::BufferHandle> Renderer::Impl::stageUpload(std::uint64_t size, std::string_view name,
                                                      UploadMode mode) {
    const rhi::BufferDesc desc{.size = size,
                               .usage = rhi::BufferUsage::TransferSrc,
                               .location = rhi::MemoryLocation::Upload,
                               .category = rhi::MemoryCategory::Staging,
                               .debugName = name};
    auto staged = device->createBuffer(desc);
    if (staged || mode != UploadMode::Bulk || staged.error().code != ErrorCode::OutOfMemory ||
        (pendingBuffers.empty() && pendingImages.empty())) {
        return staged;
    }
    const auto budget =
        device->memoryStats().categories.at(static_cast<std::size_t>(desc.category)).budget;
    if (size > budget) {
        return staged;
    }
    if (auto flushed = flushUploads(); !flushed) {
        return std::unexpected(flushed.error());
    }
    return device->createBuffer(desc);
}

} // namespace kagami::renderer

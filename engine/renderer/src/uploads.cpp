// SPDX-License-Identifier: Apache-2.0
// Upload, BLAS-build and publish passes that make meshes and images added since the last frame
// resident before this frame's first shader read.

#include "renderer_impl.hpp"

#include <algorithm>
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

[[nodiscard]] UploadIds declareCopies(Renderer::Impl& r) {
    UploadIds ids;
    if (r.pendingBuffers.empty() && r.pendingImages.empty()) {
        return ids;
    }
    std::vector<rg::BufferId> stagings;
    for (const PendingBuffer& p : r.pendingBuffers) {
        stagings.push_back(r.graph.importBuffer(p.staging, rg::ImportDesc{.name = "staging"}));
        ids.buffers.push_back(r.graph.importBuffer(p.target, rg::ImportDesc{.name = "mesh"}));
    }
    for (const PendingImage& p : r.pendingImages) {
        stagings.push_back(r.graph.importBuffer(p.staging, rg::ImportDesc{.name = "staging"}));
        ids.textures.push_back(r.graph.importTexture(p.target, rg::ImportDesc{.name = "image"}));
    }
    auto pass = r.graph.addPass("upload", rhi::QueueType::Graphics, [&r](rg::PassContext& c) {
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

[[nodiscard]] bool isPending(const Renderer::Impl& r, MeshId id) {
    return std::ranges::find(r.pendingBlas, id) != r.pendingBlas.end();
}

void declareBlasBuilds(Renderer::Impl& r, std::span<const rg::BufferId> buffers,
                       std::span<rg::AccelerationStructureId> structures) {
    const std::uint64_t alignment = r.device->accelerationStructureScratchAlignment();
    std::uint64_t scratchSize = 0;
    for (const MeshId id : r.pendingBlas) {
        const auto sizes = r.device->accelerationStructureSizes(r.meshes.get(id)->blas);
        scratchSize = alignUp(scratchSize + sizes.buildScratch, alignment);
    }
    r.ids.blasScratch = r.graph.createBuffer(
        rhi::BufferDesc{.size = scratchSize,
                        .usage = rhi::BufferUsage::AccelerationStructureScratch,
                        .category = rhi::MemoryCategory::AccelerationStructures,
                        .debugName = "blas_scratch"});
    auto pass = r.graph.addPass(
        "build_blas", rhi::QueueType::Graphics, [&r, alignment](rg::PassContext& c) {
            const rhi::BufferHandle scratch = c.buffer(r.ids.blasScratch);
            std::uint64_t offset = 0;
            for (const MeshId id : r.pendingBlas) {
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
    r.ids.blasScratch = pass.write(r.ids.blasScratch, rg::Access::AccelerationStructureScratch);
    for (std::size_t i = 0; i < r.meshOrder.size(); ++i) {
        if (isPending(r, r.meshOrder[i])) {
            structures[i] = pass.write(structures[i], rg::Access::AccelerationStructureWrite);
        }
    }
}

/// Orders the uploads before every later shader read of this and following frames: shaders
/// reach meshes and images through device addresses and bindless slots, not graph declarations.
void declarePublish(Renderer::Impl& r, const UploadIds& ids) {
    if (ids.buffers.empty() && ids.textures.empty()) {
        return;
    }
    auto pass =
        r.graph.addPass("publish_uploads", rhi::QueueType::Graphics, [](rg::PassContext&) {});
    pass.sideEffect();
    for (const rg::BufferId b : ids.buffers) {
        pass.read(b, rg::Access::StorageRead, kAllShaders);
        r.graph.exportBuffer(
            b, rg::ResourceState{.access = rg::Access::StorageRead, .stages = kAllShaders});
    }
    // Bindless images are sampled from every stage: masked VisBuffer and particles in Fragment,
    // light profiles and gobos in particle Mesh shading, lighting in Compute (#96 A03).
    for (const rg::TextureId t : ids.textures) {
        pass.read(t, rg::Access::SampledRead, kAllShaders);
        r.graph.exportTexture(
            t, rg::ResourceState{.access = rg::Access::SampledRead, .stages = kAllShaders});
    }
}

} // namespace

std::vector<rg::AccelerationStructureId> Renderer::Impl::declareUploads() {
    const UploadIds uploads = declareCopies(*this);
    // Every BLAS is read by this frame's TLAS build; new ones are built first.
    std::vector<rg::AccelerationStructureId> structures;
    for (const MeshId id : meshOrder) {
        const rg::ResourceState state =
            isPending(*this, id)
                ? rg::ResourceState{}
                : rg::ResourceState{.access = rg::Access::AccelerationStructureBuildRead,
                                    .queue = rhi::QueueType::AsyncCompute};
        structures.push_back(graph.importAccelerationStructure(
            meshes.get(id)->blas, rg::ImportDesc{.state = state, .name = "blas"}));
    }
    if (!pendingBlas.empty()) {
        declareBlasBuilds(*this, uploads.buffers, structures);
    }
    declarePublish(*this, uploads);
    return structures;
}

} // namespace kagami::renderer

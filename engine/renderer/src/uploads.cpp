// SPDX-License-Identifier: Apache-2.0
// Upload, BLAS-build and publish passes that make meshes and images added since the last frame
// resident before this frame's first shader read.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::renderer {
namespace {

constexpr auto kAllShaders =
    rg::ShaderStages::Mesh | rg::ShaderStages::Fragment | rg::ShaderStages::Compute;

struct UploadIds {
    std::vector<rg::BufferId> buffers;     ///< Copied buffers but the skins', for publication.
    std::vector<rg::BufferId> blasBuffers; ///< Only geometry inputs read by BLAS builds.
    std::vector<rg::TextureId> textures;   ///< Parallel to Impl::pendingImages.
};

void recordImageCopies(rhi::CommandList& commands, const PendingImage& p) {
    for (const PendingImage::Upload& upload : p.uploads) {
        commands.copyBufferToTexture(upload.staging, upload.offset, p.target, upload.mip);
    }
    for (std::uint32_t i = 0; i < p.keptMips; ++i) {
        commands.copyTexture(p.source, p.sourceMip + i, p.target, p.targetMip + i);
    }
}

/// Of a resource that an earlier frame published (declarePublish).
constexpr rg::ResourceState kPublishedBuffer{.access = rg::Access::StorageRead,
                                             .stages = kAllShaders};

/// Imports the staging, target and resize source of every queued image upload.
void importImages(Renderer::Impl& r, std::vector<rg::BufferId>& stagings,
                  std::vector<rg::TextureId>& targets, std::vector<rg::TextureId>& sources) {
    for (const PendingImage& p : r.pendingImages) {
        for (const rhi::BufferHandle staging : p.stagings) {
            stagings.push_back(r.graph.importBuffer(staging, rg::ImportDesc{.name = "staging"}));
        }
        targets.push_back(r.graph.importTexture(p.target, rg::ImportDesc{.name = "image"}));
        if (p.source.isValid()) {
            // Published by an earlier frame (declarePublish).
            sources.push_back(r.graph.importTexture(
                p.source,
                rg::ImportDesc{.state = {.access = rg::Access::SampledRead, .stages = kAllShaders},
                               .name = "image_source"}));
        }
    }
}

void recordBufferCopies(rhi::CommandList& commands, const PendingBuffer& p) {
    if (p.copied) {
        return;
    }
    for (const PendingBuffer::Region& region : p.regions) {
        commands.copyBuffer(region.from, region.offset, p.target, region.targetOffset, region.size);
    }
}

/// Imports the staging and replaced buffers of a queued buffer upload.
void importSources(Renderer::Impl& r, const PendingBuffer& p, std::vector<rg::BufferId>& sources) {
    if (p.staging.isValid()) {
        sources.push_back(r.graph.importBuffer(p.staging, rg::ImportDesc{.name = "staging"}));
    }
    if (p.source.isValid()) {
        sources.push_back(r.graph.importBuffer(
            p.source, rg::ImportDesc{.state = kPublishedBuffer, .name = "mesh_source"}));
    }
}

[[nodiscard]] UploadIds declareCopies(Renderer::Impl& r) {
    UploadIds ids;
    if (r.pendingBuffers.empty() && r.pendingImages.empty()) {
        return ids;
    }
    std::vector<rg::BufferId> stagings;
    std::vector<rg::BufferId> queued;
    std::vector<rg::BufferId> copied;
    for (const PendingBuffer& p : r.pendingBuffers) {
        if (p.copied) {
            // Copied by flushUploads(); only its BLAS build and publish remain.
            copied.push_back(r.graph.importBuffer(
                p.target,
                rg::ImportDesc{.state = {.access = rg::Access::TransferDst}, .name = "mesh"}));
            continue;
        }
        importSources(r, p, stagings);
        queued.push_back(r.graph.importBuffer(p.target, rg::ImportDesc{.name = "mesh"}));
    }
    std::vector<rg::TextureId> sources;
    importImages(r, stagings, ids.textures, sources);
    auto pass = r.graph.addPass("upload", rhi::QueueType::Graphics, [&r](rg::PassContext& c) {
        for (const PendingBuffer& p : r.pendingBuffers) {
            recordBufferCopies(c.commands(), p);
        }
        for (const PendingImage& p : r.pendingImages) {
            recordImageCopies(c.commands(), p);
        }
    });
    // Later frames read the targets, whether or not this one declares a reader.
    pass.sideEffect();
    for (const rg::BufferId staging : stagings) {
        pass.read(staging, rg::Access::TransferSrc);
    }
    for (const rg::TextureId source : sources) {
        pass.read(source, rg::Access::TransferSrc);
    }
    for (rg::BufferId& b : queued) {
        b = pass.write(b, rg::Access::TransferDst);
    }
    for (rg::TextureId& t : ids.textures) {
        t = pass.write(t, rg::Access::TransferDst);
    }
    std::size_t queuedIndex = 0;
    std::size_t copiedIndex = 0;
    for (const PendingBuffer& buffer : r.pendingBuffers) {
        const rg::BufferId id = buffer.copied ? copied[copiedIndex++] : queued[queuedIndex++];
        switch (buffer.kind) {
        case PendingBuffer::Kind::Mesh:
            ids.blasBuffers.push_back(id);
            ids.buffers.push_back(id);
            break;
        case PendingBuffer::Kind::EmitterTable:
            ids.buffers.push_back(id);
            break;
        case PendingBuffer::Kind::Skin:
            r.skinOf(buffer.mesh).graphId = id; // declareSkinning() hands it over
            break;
        }
    }
    return ids;
}

[[nodiscard]] std::span<const rhi::BlasTriangles> blasGeometries(Renderer::Impl& r,
                                                                 Renderer::Impl::BlasRef ref) {
    if (ref.batch != kNoIndex) {
        return r.staticBatches.batches[ref.batch].geometries;
    }
    return std::span(&r.blasLevel(ref).triangles, 1);
}

/// The least BLAS build scratch: small builds up to this run in parallel.
constexpr std::uint64_t kMinBlasScratch = std::uint64_t{16} << 20U;

/// Splits Impl::pendingBlas into batches (end indices) that fit Impl::blasScratch, which they
/// reuse one after another.
[[nodiscard]] std::vector<std::size_t> blasBatches(Renderer::Impl& r) {
    const std::uint64_t alignment = r.device->accelerationStructureScratchAlignment();
    std::vector<std::size_t> ends;
    std::uint64_t batch = 0;
    for (std::size_t i = 0; i < r.pendingBlas.size(); ++i) {
        const std::uint64_t bytes = alignUp(
            r.device->accelerationStructureSizes(r.blasLevel(r.pendingBlas[i]).handle).buildScratch,
            alignment);
        if (batch != 0 && batch + bytes > r.blasScratch.bytes) {
            ends.push_back(i);
            batch = 0;
        }
        batch += bytes;
    }
    ends.push_back(r.pendingBlas.size());
    return ends;
}

/// Builds the pending BLAS (Renderer::Impl::pendingBlas) and queries their compacted sizes.
[[nodiscard]] Result<void> declareBlasBuilds(Renderer::Impl& r,
                                             std::span<const rg::BufferId> buffers,
                                             std::span<rg::AccelerationStructureId> structures) {
    const auto imported = r.importScratch(r.blasScratch, rhi::QueueType::Graphics, "blas_scratch");
    if (!imported) {
        return std::unexpected(imported.error());
    }
    r.ids.blasScratch = *imported;
    std::size_t begin = 0;
    for (const std::size_t end : blasBatches(r)) {
        auto pass = r.graph.addPass(
            "build_blas", rhi::QueueType::Graphics, [&r, begin, end](rg::PassContext& c) {
                const rhi::BufferHandle scratch = c.buffer(r.ids.blasScratch);
                const std::uint64_t alignment = r.device->accelerationStructureScratchAlignment();
                auto& builds = r.scratchBlasBuilds;
                builds.clear();
                builds.reserve(end - begin);
                std::uint64_t offset = 0;
                for (std::size_t i = begin; i < end; ++i) {
                    const BlasLevel& level = r.blasLevel(r.pendingBlas[i]);
                    builds.push_back(
                        rhi::BlasBuild{.blas = level.handle,
                                       .geometries = blasGeometries(r, r.pendingBlas[i]),
                                       .scratchOffset = offset});
                    const auto sizes = r.device->accelerationStructureSizes(level.handle);
                    offset = alignUp(offset + sizes.buildScratch, alignment);
                }
                c.commands().buildBlas(builds, scratch);
            });
        for (const rg::BufferId b : buffers) {
            pass.read(b, rg::Access::AccelerationStructureBuildInput);
        }
        r.ids.blasScratch = pass.write(r.ids.blasScratch, rg::Access::AccelerationStructureScratch);
        for (std::size_t i = begin; i < end; ++i) {
            rg::AccelerationStructureId& id = structures[r.blasLevel(r.pendingBlas[i]).graphIndex];
            id = pass.write(id, rg::Access::AccelerationStructureWrite);
        }
        begin = end;
    }
    // docs/geometry.md §5.2: the compacted size, read on the host frames later.
    auto query =
        r.graph.addPass("query_blas_sizes", rhi::QueueType::Graphics, [&r](rg::PassContext& c) {
            for (const Renderer::Impl::BlasRef ref : r.pendingBlas) {
                c.commands().writeCompactedSize(r.blasLevel(ref).handle);
            }
        });
    query.sideEffect(); // the host reads the result
    for (const Renderer::Impl::BlasRef ref : r.pendingBlas) {
        query.read(structures[r.blasLevel(ref).graphIndex],
                   rg::Access::AccelerationStructureBuildRead);
    }
    return {};
}

/// Copies each source BLAS of this frame's compactions into the compacted one the mesh now holds.
void declareCompactions(Renderer::Impl& r, std::span<rg::AccelerationStructureId> structures) {
    auto pass = r.graph.addPass("compact_blas", rhi::QueueType::Graphics, [&r](rg::PassContext& c) {
        for (const auto& [source, target] : r.scratchCompactCopies) {
            c.commands().compactBlas(c.accelerationStructure(source),
                                     c.accelerationStructure(target));
        }
    });
    r.scratchCompactCopies.clear();
    for (const Renderer::Impl::Compaction& compaction : r.compactions) {
        // The size readback proves its Graphics build finished; the TLAS builds since then only
        // read it, so the copy (a read on Graphics) needs no wait on them.
        const rg::AccelerationStructureId source = r.graph.importAccelerationStructure(
            compaction.source,
            rg::ImportDesc{.state = {.access = rg::Access::AccelerationStructureBuildRead,
                                     .queue = rhi::QueueType::Graphics},
                           .name = "blas_source"});
        pass.read(source, rg::Access::AccelerationStructureBuildRead);
        rg::AccelerationStructureId& target = structures[r.blasLevel(compaction.blas).graphIndex];
        r.scratchCompactCopies.emplace_back(source, target);
        target = pass.write(target, rg::Access::AccelerationStructureWrite);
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
        r.graph.exportBuffer(b, kPublishedBuffer);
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

Result<rg::BufferId> Renderer::Impl::importScratch(BlasScratch& scratch, rhi::QueueType queue,
                                                   std::string_view name) {
    const std::uint64_t need = std::max(scratch.need, kMinBlasScratch);
    if (scratch.bytes < need) {
        const auto grown = device->createBuffer(
            rhi::BufferDesc{.size = need,
                            .usage = rhi::BufferUsage::AccelerationStructureScratch,
                            .category = rhi::MemoryCategory::AccelerationStructures,
                            .debugName = name});
        if (!grown) {
            return std::unexpected(grown.error());
        }
        device->destroyBuffer(std::exchange(scratch.buffer, *grown));
        scratch.bytes = need;
        scratch.used = false;
    }
    return graph.importBuffer(
        scratch.buffer,
        rg::ImportDesc{
            .state = scratch.used
                         ? rg::ResourceState{.access = rg::Access::AccelerationStructureScratch,
                                             .queue = queue}
                         : rg::ResourceState{},
            .name = name});
}

Result<rhi::BufferHandle> Renderer::Impl::createStaging(std::uint64_t size, std::string_view name) {
    const rhi::BufferDesc desc{.size = size,
                               .usage = rhi::BufferUsage::TransferSrc,
                               .location = rhi::MemoryLocation::Upload,
                               .category = rhi::MemoryCategory::Staging,
                               .debugName = name};
    auto staging = device->createBuffer(desc);
    // A bulk load (scene load before the first frame) can queue more than the Staging budget
    // (#237): upload what is queued, release its staging and try once more.
    const bool queued =
        !pendingImages.empty() || !pendingNeuralSets.empty() ||
        std::ranges::any_of(pendingBuffers, [](const PendingBuffer& p) { return !p.copied; });
    if (staging || staging.error().code != ErrorCode::OutOfMemory || !queued) {
        return staging;
    }
    if (auto flushed = flushUploads(); !flushed) {
        return std::unexpected(flushed.error());
    }
    return device->createBuffer(desc);
}

Result<void> Renderer::Impl::flushUploads() {
    if (!pendingNeuralSets.empty()) {
        if (auto r = device->waitPipeline(pipelines.tsncDecode); !r) {
            return r;
        }
        if (auto r = device->waitPipeline(pipelines.tsncMipDownsample); !r) {
            return r;
        }
    }
    // The upload graph needs a frame of its own: a graph executes once per device frame.
    if (auto begun = device->beginFrame(); !begun) {
        return begun;
    }
    graph.reset();
    ids = {};
    UploadIds uploads = declareCopies(*this);
    declareNeuralDecodes(uploads.textures);
    // Mesh buffers stay unpublished: the next frame's BLAS build and publish import them as
    // copy destinations. Images are complete once published, skins once handed over.
    declarePublish(*this, UploadIds{.textures = uploads.textures});
    for (const PendingBuffer& p : pendingBuffers) {
        if (p.kind == PendingBuffer::Kind::Skin) {
            graph.exportBuffer(skinOf(p.mesh).graphId, kSkinSource);
        }
    }
    if (auto executed = graph.execute(); !executed) {
        return executed;
    }
    for (PendingBuffer& p : pendingBuffers) {
        if (p.kind == PendingBuffer::Kind::Skin) {
            releasePendingBuffer(p);
            continue;
        }
        device->destroyBuffer(std::exchange(p.staging, {}));
        device->destroyBuffer(std::exchange(p.source, {}));
        p.copied = true;
    }
    std::erase_if(pendingBuffers,
                  [](const PendingBuffer& p) { return p.kind == PendingBuffer::Kind::Skin; });
    for (const PendingImage& p : pendingImages) {
        releasePendingImage(p);
    }
    pendingImages.clear();
    for (const PendingNeuralSet& p : pendingNeuralSets) {
        releasePendingNeuralSet(p);
    }
    pendingNeuralSets.clear();
    // Retires the staging buffers, which returns their budget.
    return device->waitIdle();
}

void Renderer::Impl::releaseUploads() {
    for (const PendingBuffer& p : pendingBuffers) {
        releasePendingBuffer(p);
    }
    for (const PendingImage& p : pendingImages) {
        releasePendingImage(p);
    }
    for (const PendingNeuralSet& p : pendingNeuralSets) {
        releasePendingNeuralSet(p);
    }
    pendingBuffers.clear();
    pendingImages.clear();
    pendingNeuralSets.clear();
}

void Renderer::Impl::releasePendingBuffer(const PendingBuffer& pending) {
    device->destroyBuffer(pending.staging);
    device->destroyBuffer(pending.source);
    MeshResource* mesh = meshes.get(pending.mesh);
    if (mesh == nullptr) {
        return;
    }
    if (pending.kind == PendingBuffer::Kind::Skin) {
        skinOf(pending.mesh).uploadPending = false;
    } else if (mesh->paging) {
        mesh->paging->uploadPending = false;
    }
}

void Renderer::Impl::releasePendingImage(const PendingImage& pending) {
    for (const rhi::BufferHandle staging : pending.stagings) {
        device->destroyBuffer(staging);
    }
    device->destroyTexture(pending.source);
    if (ImageResource* image = images.get(pending.image)) {
        image->uploadPending = false;
    }
}

void Renderer::Impl::beginCompaction() {
    // A compacted copy coexists with its source until the frame retires the source, so a full
    // budget defers the rest of the queue to a later frame rather than dropping it.
    bool full = false;
    std::erase_if(compactQueue, [this, &full](BlasRef ref) {
        const MeshResource* mesh = meshes.get(ref.mesh);
        if (mesh == nullptr && ref.batch == kNoIndex) {
            return true; // removed
        }
        if (full) {
            return false;
        }
        BlasLevel& level = blasLevel(ref);
        const std::optional<std::uint64_t> size = device->compactedSize(level.handle);
        if (!size) {
            return false;
        }
        // Asked before the driver is: clearing hundreds of MiB that then exceed the budget, every
        // frame, cost 5 ms of each.
        if (!replacementFits(*device, rhi::MemoryCategory::AccelerationStructures, *size)) {
            full = true;
            return false;
        }
        auto compacted = device->createCompactedBlas(level.handle, *size,
                                                     mesh != nullptr ? mesh->name : "static_batch");
        if (!compacted) {
            full = true;
            return false;
        }
        compactions.push_back(Compaction{.blas = ref, .source = level.handle});
        level.handle = *compacted;
        level.bytes = *size;
        level.state = BlasState::Compacting;
        return true;
    });
}

Result<void> Renderer::Impl::declareUploads(bool buildBlas) {
    UploadIds uploads = declareCopies(*this);
    declareNeuralDecodes(uploads.textures);
    // Every BLAS is read by this frame's TLAS build; pending ones are built and compacted ones
    // filled first. Solid view skips acceleration structure builds and keeps queues intact.
    scratchBlas.clear();
    if (buildBlas) {
        const auto import = [this](BlasLevel& level) {
            if (level.state == BlasState::Absent) {
                return;
            }
            const rg::ResourceState state =
                level.state == BlasState::Built
                    ? rg::ResourceState{.access = rg::Access::AccelerationStructureBuildRead,
                                        .queue = rhi::QueueType::AsyncCompute}
                    : rg::ResourceState{}; // nothing to keep yet
            level.graphIndex = static_cast<std::uint32_t>(scratchBlas.size());
            scratchBlas.push_back(graph.importAccelerationStructure(
                level.handle, rg::ImportDesc{.state = state, .name = "blas"}));
        };
        for (const MeshId id : meshOrder) {
            std::ranges::for_each(meshes.get(id)->blas, import);
        }
        for (StaticBatch& batch : staticBatches.batches) {
            import(batch.level);
        }
        if (!pendingBlas.empty()) {
            if (auto declared = declareBlasBuilds(*this, uploads.blasBuffers, scratchBlas);
                !declared) {
                return declared;
            }
            frameBuiltAccelerationStructures = true;
        }
        if (!compactions.empty()) {
            declareCompactions(*this, scratchBlas);
            frameBuiltAccelerationStructures = true;
        }
    } else if (!uploads.blasBuffers.empty()) {
        // Make uploaded mesh buffers visible to a later lit frame's BLAS build.
        auto pass =
            graph.addPass("publish_blas_inputs", rhi::QueueType::Graphics, [](rg::PassContext&) {});
        pass.sideEffect();
        for (const rg::BufferId b : uploads.blasBuffers) {
            pass.read(b, rg::Access::AccelerationStructureBuildInput);
        }
    }
    declarePublish(*this, uploads);
    return {};
}

/// After a submitted frame: its builds and compactions hold their structures from now on.
void Renderer::Impl::commitBlas() {
    blasScratch.used = blasScratch.used || !pendingBlas.empty();
    for (const BlasRef ref : pendingBlas) {
        blasLevel(ref).state = BlasState::Built;
        if (ref.batch != kNoIndex) {
            StaticBatch& batch = staticBatches.batches[ref.batch];
            batch.geometries.clear();
            device->destroyBuffer(std::exchange(batch.transforms, {}));
        }
    }
    compactQueue.insert(compactQueue.end(), pendingBlas.begin(), pendingBlas.end());
    pendingBlas.clear();
    for (const Compaction& compaction : compactions) {
        blasLevel(compaction.blas).state = BlasState::Built;
        device->destroyAccelerationStructure(compaction.source);
    }
    compactions.clear();
}

} // namespace kagami::renderer

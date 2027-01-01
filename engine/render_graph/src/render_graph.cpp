// SPDX-License-Identifier: Apache-2.0
// Declaration API and access mapping (docs/render_graph.md).

#include "graph_impl.hpp"

#include <kagami/core/assert.hpp>

namespace kagami::rg {

using rhi::PipelineStage;

namespace {

PipelineStage shaderStages(ShaderStages stages) {
    KAGAMI_ASSERT(stages != ShaderStages::None, "shader accesses need ShaderStages");
    const auto bits = static_cast<std::uint8_t>(stages);
    PipelineStage result = PipelineStage::None;
    if ((bits & static_cast<std::uint8_t>(ShaderStages::Task)) != 0) {
        result = result | PipelineStage::TaskShader;
    }
    if ((bits & static_cast<std::uint8_t>(ShaderStages::Mesh)) != 0) {
        result = result | PipelineStage::MeshShader;
    }
    if ((bits & static_cast<std::uint8_t>(ShaderStages::Fragment)) != 0) {
        result = result | PipelineStage::FragmentShader;
    }
    if ((bits & static_cast<std::uint8_t>(ShaderStages::Compute)) != 0) {
        result = result | PipelineStage::ComputeShader;
    }
    return result;
}

} // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table.
Mapping mapAccess(Access access, ShaderStages stages, ResourceKind kind) {
    using rhi::TextureLayout;
    using A = rhi::Access;
    const bool texture = kind == ResourceKind::Texture;
    const bool structure = kind == ResourceKind::AccelerationStructure;
    const auto layout = [&](TextureLayout value) -> std::optional<TextureLayout> {
        return texture ? std::optional(value) : std::nullopt;
    };
    switch (access) {
    case Access::None:
        return {};
    case Access::SampledRead:
        KAGAMI_ASSERT(texture, "SampledRead applies to textures");
        return {{shaderStages(stages), A::ShaderSampledRead},
                layout(TextureLayout::ShaderReadOnly)};
    case Access::StorageRead:
        KAGAMI_ASSERT(!structure, "use AccelerationStructureRead for structures");
        return {{shaderStages(stages), A::ShaderStorageRead}, layout(TextureLayout::General)};
    case Access::StorageWrite:
    case Access::StorageShared:
        KAGAMI_ASSERT(!structure, "use AccelerationStructureWrite for structures");
        return {{shaderStages(stages), A::ShaderStorageRead | A::ShaderStorageWrite},
                layout(TextureLayout::General)};
    case Access::ColorAttachmentWrite:
        KAGAMI_ASSERT(texture, "attachments are textures");
        return {{PipelineStage::ColorAttachmentOutput,
                 A::ColorAttachmentRead | A::ColorAttachmentWrite},
                layout(TextureLayout::ColorAttachment)};
    case Access::DepthAttachmentWrite:
        KAGAMI_ASSERT(texture, "attachments are textures");
        return {{PipelineStage::EarlyFragmentTests | PipelineStage::LateFragmentTests,
                 A::DepthStencilRead | A::DepthStencilWrite},
                layout(TextureLayout::DepthAttachment)};
    case Access::DepthAttachmentRead:
        KAGAMI_ASSERT(texture, "attachments are textures");
        return {{PipelineStage::EarlyFragmentTests | PipelineStage::LateFragmentTests,
                 A::DepthStencilRead},
                layout(TextureLayout::DepthReadOnly)};
    case Access::TransferSrc:
        KAGAMI_ASSERT(!structure, "structures are not copied");
        return {{PipelineStage::Copy, A::TransferRead}, layout(TextureLayout::TransferSrc)};
    case Access::TransferDst:
        KAGAMI_ASSERT(!structure, "structures are not copied");
        // Fills record in the clear stage, copies in the copy stage.
        return {{PipelineStage::Copy | PipelineStage::Clear, A::TransferWrite},
                layout(TextureLayout::TransferDst)};
    case Access::IndirectRead:
        KAGAMI_ASSERT(kind == ResourceKind::Buffer, "indirect arguments live in buffers");
        if (stages != ShaderStages::None) {
            return {{PipelineStage::DrawIndirect | shaderStages(stages),
                     A::IndirectRead | A::ShaderStorageRead},
                    std::nullopt};
        }
        return {{PipelineStage::DrawIndirect, A::IndirectRead}, std::nullopt};
    case Access::AccelerationStructureBuildInput:
        KAGAMI_ASSERT(kind == ResourceKind::Buffer, "build inputs are buffers");
        return {{PipelineStage::AccelerationStructureBuild, A::MemoryRead}, std::nullopt};
    case Access::AccelerationStructureScratch:
        KAGAMI_ASSERT(kind == ResourceKind::Buffer, "build scratch is a buffer");
        return {{PipelineStage::AccelerationStructureBuild,
                 A::AccelerationStructureRead | A::AccelerationStructureWrite},
                std::nullopt};
    case Access::AccelerationStructureWrite:
        KAGAMI_ASSERT(structure, "AccelerationStructureWrite applies to structures");
        return {{PipelineStage::AccelerationStructureBuild,
                 A::AccelerationStructureRead | A::AccelerationStructureWrite},
                std::nullopt};
    case Access::AccelerationStructureBuildRead:
        KAGAMI_ASSERT(structure, "AccelerationStructureBuildRead applies to structures");
        return {{PipelineStage::AccelerationStructureBuild, A::AccelerationStructureRead},
                std::nullopt};
    case Access::AccelerationStructureRead:
        KAGAMI_ASSERT(structure, "AccelerationStructureRead applies to structures");
        return {{shaderStages(stages), A::AccelerationStructureRead}, std::nullopt};
    case Access::Present:
        KAGAMI_ASSERT(texture, "only swapchain images are presented");
        return {{PipelineStage::None, A::None}, layout(TextureLayout::Present)};
    case Access::HostRead:
        KAGAMI_ASSERT(kind == ResourceKind::Buffer, "host reads go through buffers");
        return {{PipelineStage::Host, A::HostRead}, std::nullopt};
    }
    KAGAMI_ASSERT(false, "unknown Access");
    return {};
}

std::string_view toString(Access access) noexcept {
    switch (access) {
    case Access::None:
        return "None";
    case Access::SampledRead:
        return "SampledRead";
    case Access::StorageRead:
        return "StorageRead";
    case Access::StorageWrite:
        return "StorageWrite";
    case Access::StorageShared:
        return "StorageShared";
    case Access::ColorAttachmentWrite:
        return "ColorAttachmentWrite";
    case Access::DepthAttachmentWrite:
        return "DepthAttachmentWrite";
    case Access::DepthAttachmentRead:
        return "DepthAttachmentRead";
    case Access::TransferSrc:
        return "TransferSrc";
    case Access::TransferDst:
        return "TransferDst";
    case Access::IndirectRead:
        return "IndirectRead";
    case Access::AccelerationStructureBuildInput:
        return "AccelerationStructureBuildInput";
    case Access::AccelerationStructureScratch:
        return "AccelerationStructureScratch";
    case Access::AccelerationStructureWrite:
        return "AccelerationStructureWrite";
    case Access::AccelerationStructureBuildRead:
        return "AccelerationStructureBuildRead";
    case Access::AccelerationStructureRead:
        return "AccelerationStructureRead";
    case Access::Present:
        return "Present";
    case Access::HostRead:
        return "HostRead";
    }
    return "Unknown";
}

bool isWrite(Access access) noexcept {
    switch (access) {
    case Access::StorageWrite:
    case Access::StorageShared:
    case Access::ColorAttachmentWrite:
    case Access::DepthAttachmentWrite:
    case Access::TransferDst:
    case Access::AccelerationStructureScratch:
    case Access::AccelerationStructureWrite:
        return true;
    case Access::None:
    case Access::SampledRead:
    case Access::StorageRead:
    case Access::DepthAttachmentRead:
    case Access::TransferSrc:
    case Access::IndirectRead:
    case Access::AccelerationStructureBuildInput:
    case Access::AccelerationStructureBuildRead:
    case Access::AccelerationStructureRead:
    case Access::Present:
    case Access::HostRead:
        return false;
    }
    KAGAMI_ASSERT(false, "unknown Access");
    return false;
}

// --- RenderGraph declaration ---------------------------------------------------------------------

RenderGraph::RenderGraph(rhi::Device* device) : impl_(std::make_unique<Impl>()) {
    impl_->device = device;
}

RenderGraph::~RenderGraph() {
    if (impl_->device != nullptr) {
        for (SlotCache& slot : impl_->slots) {
            impl_->releaseSlot(slot);
        }
    }
}

void RenderGraph::reset() {
    Impl& d = *impl_;
    d.resources.clear();
    d.uses.clear();
    d.passes.clear();
    d.compiled = false;
}

void RenderGraph::releaseTransients() {
    for (SlotCache& slot : impl_->slots) {
        impl_->releaseSlot(slot);
    }
}

std::uint32_t RenderGraph::Impl::addResource(Resource resource) {
    resources.push_back(resource);
    return static_cast<std::uint32_t>(resources.size() - 1);
}

TextureId RenderGraph::createTexture(const rhi::TextureDesc& desc) {
    Resource resource{.kind = ResourceKind::Texture, .textureDesc = desc};
    resource.textureDesc.category = rhi::MemoryCategory::TransientTargets;
    return TextureId{.index = impl_->addResource(resource)};
}

BufferId RenderGraph::createBuffer(const rhi::BufferDesc& desc) {
    KAGAMI_ASSERT(desc.location == rhi::MemoryLocation::Device,
                  "transient buffers are device-local; import host-visible buffers");
    Resource resource{.kind = ResourceKind::Buffer, .bufferDesc = desc};
    resource.bufferDesc.category = rhi::MemoryCategory::TransientTargets;
    return BufferId{.index = impl_->addResource(resource)};
}

TextureId RenderGraph::importTexture(rhi::TextureHandle texture, const ImportDesc& desc) {
    KAGAMI_ASSERT(texture.isValid(), "importing an invalid texture");
    return TextureId{
        .index = impl_->addResource(Resource{.kind = ResourceKind::Texture,
                                             .imported = true,
                                             .texture = texture,
                                             .concurrentImport = impl_->device != nullptr &&
                                                                 impl_->device->concurrent(texture),
                                             .initial = desc.state,
                                             .wait = desc.wait})};
}

TextureId RenderGraph::importSwapchainImage(rhi::SwapchainHandle swapchain,
                                            rhi::TextureHandle image, std::string_view /*name*/) {
    KAGAMI_ASSERT(swapchain.isValid() && image.isValid(), "importing an invalid swapchain image");
    return TextureId{.index = impl_->addResource(Resource{.kind = ResourceKind::Texture,
                                                          .imported = true,
                                                          .texture = image,
                                                          .swapchain = swapchain})};
}

BufferId RenderGraph::importBuffer(rhi::BufferHandle buffer, const ImportDesc& desc) {
    KAGAMI_ASSERT(buffer.isValid(), "importing an invalid buffer");
    return BufferId{
        .index = impl_->addResource(Resource{.kind = ResourceKind::Buffer,
                                             .imported = true,
                                             .buffer = buffer,
                                             .concurrentImport = impl_->device != nullptr &&
                                                                 impl_->device->concurrent(buffer),
                                             .initial = desc.state,
                                             .wait = desc.wait})};
}

AccelerationStructureId
RenderGraph::importAccelerationStructure(rhi::AccelerationStructureHandle structure,
                                         const ImportDesc& desc) {
    KAGAMI_ASSERT(structure.isValid(), "importing an invalid acceleration structure");
    return AccelerationStructureId{
        .index = impl_->addResource(Resource{.kind = ResourceKind::AccelerationStructure,
                                             .imported = true,
                                             .structure = structure,
                                             .initial = desc.state,
                                             .wait = desc.wait})};
}

PassBuilder RenderGraph::addPass(std::string_view name, rhi::QueueType queue,
                                 PassCallback callback) {
    Impl& d = *impl_;
    KAGAMI_ASSERT(static_cast<bool>(callback), "a pass needs a callback");
    d.passes.push_back(Pass{.name = name,
                            .queue = queue,
                            .callback = callback,
                            .firstUse = static_cast<std::uint32_t>(d.uses.size())});
    d.compiled = false;
    return {*this, static_cast<std::uint32_t>(d.passes.size() - 1)};
}

void RenderGraph::Impl::exportResource(std::uint32_t resource, ResourceKind kind,
                                       std::uint32_t version, const ResourceState& state) {
    KAGAMI_ASSERT(resource < resources.size(), "invalid resource id");
    Resource& r = resources[resource];
    KAGAMI_ASSERT(r.kind == kind, "resource id of the wrong kind");
    KAGAMI_ASSERT(r.imported, "only imported resources are exported");
    KAGAMI_ASSERT(r.version == version, "exporting a stale resource version");
    KAGAMI_ASSERT(!r.exported, "resource exported twice");
    KAGAMI_ASSERT(!isWrite(state.access), "export states are reads");
    KAGAMI_ASSERT(state.access != Access::Present ||
                      (r.swapchain.isValid() && state.queue == rhi::QueueType::Graphics),
                  "only swapchain images are presented, on the graphics queue");
    KAGAMI_ASSERT(!r.swapchain.isValid() || state.access == Access::Present,
                  "swapchain images are exported with Access::Present");
    r.exported = true;
    r.final = state;
    compiled = false;
}

void RenderGraph::exportTexture(TextureId texture, const ResourceState& state) {
    impl_->exportResource(texture.index, ResourceKind::Texture, texture.version, state);
}

void RenderGraph::exportBuffer(BufferId buffer, const ResourceState& state) {
    impl_->exportResource(buffer.index, ResourceKind::Buffer, buffer.version, state);
}

void RenderGraph::exportAccelerationStructure(AccelerationStructureId structure,
                                              const ResourceState& state) {
    impl_->exportResource(structure.index, ResourceKind::AccelerationStructure, structure.version,
                          state);
}

const Plan& RenderGraph::plan() const noexcept {
    return impl_->plan;
}

rhi::SyncPoint RenderGraph::exportSyncPoint(TextureId texture) const {
    return impl_->exportSyncPoint(texture.index, ResourceKind::Texture);
}

rhi::SyncPoint RenderGraph::exportSyncPoint(BufferId buffer) const {
    return impl_->exportSyncPoint(buffer.index, ResourceKind::Buffer);
}

rhi::SyncPoint RenderGraph::exportSyncPoint(AccelerationStructureId structure) const {
    return impl_->exportSyncPoint(structure.index, ResourceKind::AccelerationStructure);
}

const Resource& RenderGraph::Impl::resource(std::uint32_t index, ResourceKind kind) const {
    KAGAMI_ASSERT(index < resources.size(), "invalid resource id");
    const Resource& r = resources[index];
    KAGAMI_ASSERT(r.kind == kind, "resource id of the wrong kind");
    return r;
}

rhi::SyncPoint RenderGraph::Impl::exportSyncPoint(std::uint32_t index, ResourceKind kind) const {
    const Resource& r = resource(index, kind);
    KAGAMI_ASSERT(r.exported && compiled, "no export sync point before execute()");
    if (r.exportBatch == kInvalidIndex) {
        // No submission touched it this frame: it is ready once its import wait is.
        return r.wait.value_or(rhi::SyncPoint{.queue = r.final.queue, .value = 0});
    }
    KAGAMI_ASSERT(r.exportBatch < batchSignals.size(), "no export sync point before execute()");
    return batchSignals[r.exportBatch];
}

std::uint64_t RenderGraph::passTimingsFrame() const noexcept {
    return impl_->publishedFrame;
}

void RenderGraph::collectFrameTimings() {
    auto& d = *impl_;
    KAGAMI_ASSERT(d.device != nullptr, "collectFrameTimings() requires an attached device");
    d.publishTimings(d.slots[d.device->frameIndex() % rhi::kFramesInFlight]);
    d.emitProfilerZones();
}

std::span<const PassTiming> RenderGraph::passTimings() const noexcept {
    return impl_->timings;
}

// --- PassBuilder ---------------------------------------------------------------------------------

std::uint32_t RenderGraph::Impl::addUse(std::uint32_t pass, std::uint32_t resource,
                                        ResourceKind kind, std::uint32_t version, Access access,
                                        ShaderStages stages, bool write) {
    KAGAMI_ASSERT(pass + 1 == passes.size(), "declare accesses before adding the next pass");
    KAGAMI_ASSERT(resource < resources.size(), "invalid resource id");
    Resource& r = resources[resource];
    KAGAMI_ASSERT(r.kind == kind, "resource id of the wrong kind");
    KAGAMI_ASSERT(r.version == version, "access to a stale resource version");
    KAGAMI_ASSERT(isWrite(access) == write, "read()/write() does not match the access");
    KAGAMI_ASSERT(access != Access::None && access != Access::Present && access != Access::HostRead,
                  "None, Present and HostRead are import/export states");
    Pass& p = passes[pass];
    KAGAMI_ASSERT(!r.swapchain.isValid() || p.queue == rhi::QueueType::Graphics,
                  "swapchain images are used on the graphics queue only");
    KAGAMI_ASSERT(r.lastUsePass != pass, "a resource is used once per pass");
    static_cast<void>(mapAccess(access, stages, kind)); // validates access/kind/stages
    uses.push_back(Use{.resource = resource, .access = access, .stages = stages, .write = write});
    r.lastUsePass = pass;
    ++p.useCount;
    compiled = false;
    if (write) {
        ++r.version;
    }
    return r.version;
}

void PassBuilder::read(TextureId texture, Access access, ShaderStages stages) {
    graph_->impl_->addUse(pass_, texture.index, ResourceKind::Texture, texture.version, access,
                          stages, false);
}

void PassBuilder::read(BufferId buffer, Access access, ShaderStages stages) {
    graph_->impl_->addUse(pass_, buffer.index, ResourceKind::Buffer, buffer.version, access, stages,
                          false);
}

void PassBuilder::read(AccelerationStructureId structure, Access access, ShaderStages stages) {
    graph_->impl_->addUse(pass_, structure.index, ResourceKind::AccelerationStructure,
                          structure.version, access, stages, false);
}

TextureId PassBuilder::write(TextureId texture, Access access, ShaderStages stages) {
    return TextureId{.index = texture.index,
                     .version = graph_->impl_->addUse(pass_, texture.index, ResourceKind::Texture,
                                                      texture.version, access, stages, true)};
}

BufferId PassBuilder::write(BufferId buffer, Access access, ShaderStages stages) {
    return BufferId{.index = buffer.index,
                    .version = graph_->impl_->addUse(pass_, buffer.index, ResourceKind::Buffer,
                                                     buffer.version, access, stages, true)};
}

AccelerationStructureId PassBuilder::write(AccelerationStructureId structure, Access access) {
    return AccelerationStructureId{.index = structure.index,
                                   .version = graph_->impl_->addUse(
                                       pass_, structure.index, ResourceKind::AccelerationStructure,
                                       structure.version, access, ShaderStages::None, true)};
}

void PassBuilder::sideEffect() {
    KAGAMI_ASSERT(pass_ + 1 == graph_->impl_->passes.size(),
                  "declare side effects before adding the next pass");
    graph_->impl_->passes[pass_].sideEffect = true;
}

// --- PassContext ---------------------------------------------------------------------------------

rhi::TextureHandle PassContext::texture(TextureId id) const {
    return graph_->impl_->resource(id.index, ResourceKind::Texture).texture;
}

rhi::BufferHandle PassContext::buffer(BufferId id) const {
    return graph_->impl_->resource(id.index, ResourceKind::Buffer).buffer;
}

rhi::AccelerationStructureHandle
PassContext::accelerationStructure(AccelerationStructureId id) const {
    return graph_->impl_->resource(id.index, ResourceKind::AccelerationStructure).structure;
}

} // namespace kagami::rg

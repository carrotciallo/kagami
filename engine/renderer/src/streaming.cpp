// SPDX-License-Identifier: Apache-2.0
// Texture streaming (docs/geometry.md §6.1, §6.3) and the residency requests' staging, which
// mesh_streaming.cpp shares. resolve and translucent_resolve write, per
// sampled slot, the finest level a pixel's footprint needs (texture feedback). The CPU reads a
// frame slot's feedback when the slot comes around, fits the wanted levels of every streamed image
// into the Textures budget, and moves each image to its fitted top level: a smaller image when
// levels must go, a larger one once the runtime has loaded the missing levels into staging. A
// resized image is a new texture with a new bindless slot; the kept levels are copied on the GPU
// and the old texture retires through the timeline.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
/// A texture wants the finest level feedback asked for within this many frames, and keeps a
/// resident one for kStreamingHoldFrames.
constexpr std::uint64_t kWantFrames = 8;
/// Staging handed out per frame (docs/geometry.md §6.1, *calibrate*). One level larger than
/// this still goes out alone.
constexpr std::uint64_t kFrameStagingBytes = std::uint64_t{64} << 20U;
/// shaders/common/material.slang writes level + kFeedbackBias, relative to the resident mip 0.
constexpr std::int64_t kFeedbackBias = 16;
constexpr std::uint32_t kNoFeedback = ~0U;
constexpr std::uint64_t kFeedbackBytes = std::uint64_t{gpu::kMaxSampledTextures} * 4;
/// Feedback hits decay by this factor per frame (the fit's priority).
constexpr float kHitDecay = 0.875F;
/// Budget kept free for the largest replacement, which coexists with the resource it replaces
/// (docs/geometry.md §6.1, *calibrate*).
constexpr std::uint64_t kMaxHeadroom = std::uint64_t{64} << 20U;

/// The finest level feedback asked for within `frames` before `now`, or the tail.
[[nodiscard]] std::uint32_t finestAsked(const ImageResource& image, std::uint64_t now,
                                        std::uint64_t frames) {
    for (std::uint32_t level = 0; level < image.tail; ++level) {
        // asked holds frame + 1, so 0 is never.
        if (image.asked.at(level) != 0 && now + 1 - image.asked.at(level) < frames) {
            return level;
        }
    }
    return image.tail;
}

/// Fit and request order: from the tail upwards, the coarsest missing level relative to what
/// its image wants goes first, so a short budget leaves every texture about equally far from its
/// wanted level; ties go to the more often seen texture.
[[nodiscard]] bool fitsBefore(const ResidencyState::FitItem& a, const ResidencyState::FitItem& b) {
    if (a.rank != b.rank) {
        return a.rank > b.rank;
    }
    if (a.priority != b.priority) {
        return a.priority > b.priority;
    }
    if (a.image.index() != b.image.index()) {
        return a.image.index() < b.image.index();
    }
    return a.level > b.level;
}

/// Marks, per streamed image, the finest full-chain level a frame's feedback asked for.
void readFeedback(Renderer::Impl& r, std::span<const std::byte> bytes, std::uint64_t now) {
    const std::vector<ResidencyState::SlotOwner>& owners = r.streaming.slotOwners;
    const std::size_t count = std::min(owners.size(), bytes.size() / 4);
    for (std::size_t slot = 0; slot < count; ++slot) {
        std::uint32_t word = 0;
        std::memcpy(&word, bytes.subspan(slot * 4, 4).data(), 4);
        ImageResource* image = word == kNoFeedback ? nullptr : r.images.get(owners[slot].image);
        if (image == nullptr || !image->streamed()) {
            continue; // a slot reused for a fixed image since
        }
        const std::int64_t level =
            std::clamp<std::int64_t>(std::int64_t{owners[slot].top} + word - kFeedbackBias, 0,
                                     std::int64_t{image->mipLevels} - 1);
        image->asked.at(static_cast<std::size_t>(level)) = now + 1;
        image->hits += 1.0F;
    }
}

/// Fits what the budget cannot hold whole: the tails stay, and the remaining levels go in
/// fitsBefore order while they fit into `available`. A resident level counts one rank higher, so
/// that textures about equally far from their wanted levels do not take turns.
void fitShortBudget(Renderer::Impl& r, std::uint64_t available) {
    std::uint64_t total = 0;
    std::vector<ResidencyState::FitItem>& items = r.scratchFitItems;
    items.clear();
    r.images.forEach([&](ImageId id, ImageResource& image) {
        if (!image.streamed()) {
            return;
        }
        image.fit = image.tail;
        total += image.bytesAtTop.at(image.tail);
        for (std::uint32_t level = image.want; level < image.tail; ++level) {
            const std::uint32_t resident = level >= image.top ? 1 : 0;
            items.push_back(ResidencyState::FitItem{.image = id,
                                                    .level = level,
                                                    .rank = level - image.want + resident,
                                                    .priority = image.hits,
                                                    .bytes = image.bytesAtTop.at(level) -
                                                             image.bytesAtTop.at(level + 1)});
        }
    });
    std::ranges::sort(items, fitsBefore);
    for (const ResidencyState::FitItem& item : items) {
        ImageResource& image = *r.images.get(item.image);
        if (image.fit == item.level + 1 && total + item.bytes <= available) {
            image.fit = item.level;
            total += item.bytes;
        }
    }
}

/// docs/geometry.md §6.1: sets each streamed image's want, and its fit within budget - headroom -
/// the fixed images.
void fitLevels(Renderer::Impl& r, bool converge, std::uint64_t now) {
    std::uint64_t streamedBytes = 0;
    std::uint64_t& wantedBytes = r.streaming.textures.wantedBytes;
    r.images.forEach([&](ImageId, ImageResource& image) {
        if (!image.streamed()) {
            return;
        }
        const std::uint32_t wanted = finestAsked(image, now, kWantFrames);
        const std::uint32_t held = finestAsked(image, now, kStreamingHoldFrames);
        image.want = converge ? 0 : std::min(wanted, std::max(image.top, held));
        image.fit = image.want;
        image.hits *= kHitDecay;
        streamedBytes += image.bytesAtTop.at(image.top);
        wantedBytes += image.bytesAtTop.at(image.want);
    });
    const std::uint64_t available = streamingRoom(*r.device, rhi::MemoryCategory::Textures,
                                                  r.streaming.retiringImages, streamedBytes);
    if (wantedBytes > available) {
        fitShortBudget(r, available);
    }
}

/// Moves `image` towards its fit: shrinks at once, grows as far as the staged levels reach, and
/// appends the levels still to load to `requests`.
void applyFit(Renderer::Impl& r, ImageId id, ImageResource& image,
              std::vector<ResidencyState::FitItem>& requests) {
    const auto filled = [&image](std::uint32_t level) {
        return image.staged.at(level).isValid() && (image.reading & (1U << level)) == 0;
    };
    // Filled levels the fit no longer wants give their staging back.
    for (std::uint32_t level = 0; level < image.fit; ++level) {
        if (filled(level)) {
            r.device->destroyBuffer(std::exchange(image.staged.at(level), {}));
        }
    }
    if (!image.uploadPending) {
        std::uint32_t top = image.fit;
        if (image.fit < image.top) {
            top = image.top;
            while (top > image.fit && filled(top - 1)) {
                --top;
            }
        }
        if (top != image.top) {
            r.resizeImage(id, image, top);
        }
    }
    GpuStats::Residency& stats = r.streaming.textures;
    stats.residentBytes += image.bytesAtTop.at(image.top);
    stats.missing += image.top > image.want ? image.top - image.want : 0;
    for (std::uint32_t level = image.fit; level < image.top; ++level) {
        if (!image.staged.at(level).isValid()) {
            requests.push_back(ResidencyState::FitItem{.image = id,
                                                       .level = level,
                                                       .rank = level - image.want,
                                                       .priority = image.hits,
                                                       .bytes = levelBytes(image, level)});
        }
    }
}

/// Material records name sampled slots: rebuilds the ones that sample a `resized` image.
void rebindMaterials(Renderer::Impl& r, std::span<const PendingImage> resized) {
    if (resized.empty()) {
        return;
    }
    // By image index. Every material is tested, so the test must not touch the image itself.
    std::vector<std::uint8_t>& stale = r.scratchStaleImages;
    stale.assign(stale.size(), 0);
    for (const PendingImage& p : resized) {
        stale.resize(std::max<std::size_t>(stale.size(), p.image.index() + 1), 0);
        stale[p.image.index()] = 1;
    }
    r.materials.forEach([&](MaterialId, Renderer::Impl::MaterialGpu& material) {
        const bool rebind = std::ranges::any_of(material.images, [&stale](ImageId id) {
            return id.isValid() && id.index() < stale.size() && stale[id.index()] != 0;
        });
        if (rebind) {
            auto remade = makeMaterial(r, material.desc);
            KAGAMI_ASSERT(remade.has_value(), "a material that was valid stays valid");
            material = *std::move(remade);
        }
    });
}

/// Where a requested part keeps its staging buffer and its bit of the reads in flight; null when
/// its resource is gone.
struct StagedPart {
    rhi::BufferHandle* staged = nullptr;
    std::uint32_t* reading = nullptr;
    std::uint32_t bit = 1;
};

[[nodiscard]] StagedPart stagedPart(Renderer::Impl& r, const ResidencyRequest& request) {
    if (const auto* page = std::get_if<MeshPage>(&request)) {
        MeshResource* mesh = r.meshes.get(page->mesh);
        return mesh != nullptr && mesh->paging
                   ? StagedPart{.staged = &mesh->paging->staged, .reading = &mesh->paging->reading}
                   : StagedPart{};
    }
    const auto& level = std::get<ImageMip>(request);
    ImageResource* image = r.images.get(level.image);
    return image != nullptr ? StagedPart{.staged = &image->staged.at(level.mip),
                                         .reading = &image->reading,
                                         .bit = 1U << level.mip}
                            : StagedPart{};
}

} // namespace

std::uint64_t streamingRoom(const rhi::Device& device, rhi::MemoryCategory category,
                            RetiringBytes& retiring, std::uint64_t streamedBytes) {
    // beginFrame waited for the frame kFramesInFlight ago, so what it replaced is refunded.
    const std::uint64_t now = device.frameIndex();
    std::erase_if(retiring, [now](const auto& r) { return now >= r.first + rhi::kFramesInFlight; });
    for (const auto& [frame, bytes] : retiring) {
        streamedBytes += bytes;
    }
    const rhi::MemoryCategoryStats memory =
        device.memoryStats().categories.at(static_cast<std::size_t>(category));
    const std::uint64_t others = memory.used - std::min(memory.used, streamedBytes);
    const std::uint64_t reserved = std::min(kMaxHeadroom, memory.budget / 8) + others;
    return memory.budget - std::min(memory.budget, reserved);
}

bool replacementFits(const rhi::Device& device, rhi::MemoryCategory category, std::uint64_t bytes) {
    const rhi::MemoryCategoryStats memory =
        device.memoryStats().categories.at(static_cast<std::size_t>(category));
    return memory.used + bytes <= memory.budget;
}

void Renderer::Impl::ownSlot(ImageId image, const ImageResource& resource) {
    std::vector<ResidencyState::SlotOwner>& owners = streaming.slotOwners;
    if (owners.size() <= resource.sampled) {
        owners.resize(resource.sampled + 1);
    }
    owners[resource.sampled] = {.image = image, .top = resource.top};
}

void Renderer::Impl::updateStreaming(const FrameDesc& frame, std::uint32_t slotIndex) {
    ResidencyState& st = streaming;
    st.textures = {};
    st.geometry = {};
    st.frameStaging = 0;
    st.accelerationStructures = {};
    st.requests.clear();
    updateMeshStreaming(frame.accumulation == Accumulation::Converge);
    updateBlasResidency();
    const std::uint64_t now = device->frameIndex();
    if (std::exchange(st.feedbackWritten.at(slotIndex), false)) {
        readFeedback(*this, device->mappedBytes(st.feedback.at(slotIndex)), now);
    }
    if (st.streamedImages == 0) {
        return;
    }
    fitLevels(*this, frame.accumulation == Accumulation::Converge, now);
    std::vector<ResidencyState::FitItem>& requests = scratchFitRequests;
    requests.clear();
    const std::size_t pendingBefore = pendingImages.size();
    images.forEach([&](ImageId id, ImageResource& image) {
        if (image.streamed()) {
            applyFit(*this, id, image, requests);
        }
    });
    rebindMaterials(*this, std::span(pendingImages).subspan(pendingBefore));
    std::ranges::sort(requests, fitsBefore);
    for (const ResidencyState::FitItem& r : requests) {
        st.requests.emplace_back(ImageMip{.image = r.image, .mip = r.level, .bytes = r.bytes});
    }
}

void Renderer::Impl::resizeImage(ImageId id, ImageResource& image, std::uint32_t top) {
    if (!replacementFits(*device, rhi::MemoryCategory::Textures, image.bytesAtTop.at(top))) {
        return; // until replaced images retire
    }
    auto texture = device->createTexture(
        rhi::TextureDesc{.width = std::max(image.width >> top, 1U),
                         .height = std::max(image.height >> top, 1U),
                         .mipLevels = image.mipLevels - top,
                         .format = image.format,
                         .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::TransferDst |
                                  rhi::TextureUsage::TransferSrc,
                         .category = rhi::MemoryCategory::Textures,
                         .debugName = image.name});
    if (!texture) {
        // §6.1: the driver is out of memory despite the budget; keep the current residency.
        ++streaming.textures.failedAllocations;
        return;
    }
    PendingImage pending{.image = id, .target = *texture, .source = image.texture};
    if (top < image.top) {
        for (std::uint32_t level = top; level < image.top; ++level) {
            const rhi::BufferHandle staged = std::exchange(image.staged.at(level), {});
            pending.uploads.push_back({.staging = staged, .offset = 0, .mip = level - top});
            pending.stagings.push_back(staged);
            streaming.textures.uploadedBytes += levelBytes(image, level);
        }
        pending.targetMip = image.top - top;
        pending.keptMips = image.mipLevels - image.top;
    } else {
        streaming.textures.evicted += top - image.top;
        pending.sourceMip = top - image.top;
        pending.keptMips = image.mipLevels - top;
    }
    streaming.retiringImages.emplace_back(device->frameIndex(), image.bytesAtTop.at(image.top));
    pendingImages.push_back(std::move(pending));
    image.texture = *texture;
    image.sampled = device->sampledIndex(*texture);
    image.top = top;
    image.uploadPending = true;
    ownSlot(id, image);
}

Result<std::span<std::byte>> Renderer::Impl::stagingFor(const ResidencyRequest& request) {
    ResidencyState& st = streaming;
    const auto it = std::ranges::find(st.requests, request);
    if (it == st.requests.end()) {
        return makeError(ErrorCode::InvalidArgument, "not a listed residency request");
    }
    const std::uint64_t bytes = bytesOf(request);
    if (st.reads >= kMaxStreamingReads ||
        (st.frameStaging > 0 && st.frameStaging + bytes > kFrameStagingBytes)) {
        return makeError(ErrorCode::OutOfMemory, "streaming reads are throttled this frame");
    }
    auto staging = device->createBuffer(rhi::BufferDesc{.size = bytes,
                                                        .usage = rhi::BufferUsage::TransferSrc,
                                                        .location = rhi::MemoryLocation::Upload,
                                                        .category = rhi::MemoryCategory::Staging,
                                                        .debugName = "streaming_staging"});
    if (!staging) {
        return std::unexpected(staging.error());
    }
    const StagedPart part = stagedPart(*this, request);
    KAGAMI_ASSERT(part.staged != nullptr, "a listed request names a live resource");
    *part.staged = *staging;
    *part.reading |= part.bit;
    ++st.reads;
    st.frameStaging += bytes;
    st.requests.erase(it);
    return device->mappedBytes(*staging).first(bytes);
}

void Renderer::Impl::commitResidency(const ResidencyRequest& request, bool filled) {
    ResidencyState& st = streaming;
    KAGAMI_ASSERT(st.reads > 0, "commitResidency without stagingFor");
    --st.reads;
    const auto orphan =
        std::ranges::find(st.orphans, request, [](const auto& o) { return o.first; });
    if (orphan != st.orphans.end()) {
        device->destroyBuffer(orphan->second);
        st.orphans.erase(orphan);
        return;
    }
    const StagedPart part = stagedPart(*this, request);
    KAGAMI_ASSERT(part.staged != nullptr && (*part.reading & part.bit) != 0,
                  "commitResidency without stagingFor");
    *part.reading &= ~part.bit;
    if (!filled) {
        device->destroyBuffer(std::exchange(*part.staged, {}));
    }
}

void Renderer::Impl::declareTextureFeedback() {
    ids.textureFeedback = {};
    if (streaming.streamedImages == 0) {
        return;
    }
    ids.textureFeedback = graph.createBuffer(
        rhi::BufferDesc{.size = kFeedbackBytes,
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferSrc |
                                 rhi::BufferUsage::TransferDst,
                        .category = rhi::MemoryCategory::TransientTargets,
                        .debugName = "texture_feedback"});
    auto pass = graph.addPass(
        "texture_feedback_clear", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            c.commands().fillBuffer(c.buffer(ids.textureFeedback), 0, kFeedbackBytes, kNoFeedback);
        });
    ids.textureFeedback = pass.write(ids.textureFeedback, rg::Access::TransferDst);
}

std::uint64_t Renderer::Impl::textureFeedbackAddress(const rg::PassContext& context) const {
    return ids.textureFeedback.isValid()
               ? device->bufferAddress(context.buffer(ids.textureFeedback))
               : 0;
}

void Renderer::Impl::writeTextureFeedback(rg::PassBuilder& pass) {
    if (ids.textureFeedback.isValid()) {
        ids.textureFeedback = pass.write(ids.textureFeedback, rg::Access::StorageWrite, kCompute);
    }
}

Result<void> Renderer::Impl::declareTextureFeedbackReadback(std::uint32_t slotIndex) {
    if (!ids.textureFeedback.isValid()) {
        return {};
    }
    rhi::BufferHandle& host = streaming.feedback.at(slotIndex);
    if (!host.isValid()) {
        auto buffer =
            device->createBuffer(rhi::BufferDesc{.size = kFeedbackBytes,
                                                 .usage = rhi::BufferUsage::TransferDst,
                                                 .location = rhi::MemoryLocation::Readback,
                                                 .category = rhi::MemoryCategory::Staging,
                                                 .debugName = "texture_feedback"});
        if (!buffer) {
            return std::unexpected(buffer.error());
        }
        host = *buffer;
    }
    rg::BufferId target = graph.importBuffer(host, rg::ImportDesc{.name = "texture_feedback_host"});
    auto pass = graph.addPass("texture_feedback_readback", rhi::QueueType::Graphics,
                              [this, target](rg::PassContext& c) {
                                  c.commands().copyBuffer(c.buffer(ids.textureFeedback), 0,
                                                          c.buffer(target), 0, kFeedbackBytes);
                              });
    pass.read(ids.textureFeedback, rg::Access::TransferSrc);
    target = pass.write(target, rg::Access::TransferDst);
    graph.exportBuffer(target, rg::ResourceState{.access = rg::Access::HostRead});
    streaming.feedbackWritten.at(slotIndex) = true;
    return {};
}

} // namespace kagami::renderer

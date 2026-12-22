// SPDX-License-Identifier: Apache-2.0
// Texture streaming (docs/geometry.md §6.1, §6.3). resolve and translucent_resolve write, per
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
#include <vector>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
/// A texture wants the finest level feedback asked for within this many frames...
constexpr std::uint64_t kWantFrames = 8;
/// ...and keeps a resident level until no feedback asked for it for this many.
constexpr std::uint64_t kHoldFrames = 120;
/// Staging handed out per frame (docs/geometry.md §6.1, *calibrate*). One level larger than
/// this still goes out alone.
constexpr std::uint64_t kFrameStagingBytes = std::uint64_t{64} << 20U;
/// Budget kept free for the largest replacement, which coexists with the image it replaces.
constexpr std::uint64_t kMaxHeadroom = std::uint64_t{64} << 20U;
/// shaders/common/material.slang writes level + kFeedbackBias, relative to the resident mip 0.
constexpr std::int64_t kFeedbackBias = 16;
constexpr std::uint32_t kNoFeedback = ~0U;
constexpr std::uint64_t kFeedbackBytes = std::uint64_t{gpu::kMaxSampledTextures} * 4;
/// Feedback hits decay by this factor per frame (the fit's priority).
constexpr float kHitDecay = 0.875F;

[[nodiscard]] std::uint64_t levelBytes(const ImageResource& image, std::uint32_t level) {
    const std::uint64_t block = rhi::blockExtent(image.format);
    const std::uint64_t columns = (std::max(image.width >> level, 1U) + block - 1) / block;
    const std::uint64_t rows = (std::max(image.height >> level, 1U) + block - 1) / block;
    return columns * rows * rhi::bytesPerTexel(image.format);
}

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
[[nodiscard]] bool fitsBefore(const TextureStreaming::FitItem& a,
                              const TextureStreaming::FitItem& b) {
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
    const std::vector<TextureStreaming::SlotOwner>& owners = r.streaming.slotOwners;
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

[[nodiscard]] rhi::MemoryCategoryStats textureMemory(const rhi::Device& device) {
    return device.memoryStats().categories.at(
        static_cast<std::size_t>(rhi::MemoryCategory::Textures));
}

/// Bytes of the replaced images that have not retired yet. They will be free: counting them
/// against the fit would evict further levels for a few frames, whose images retire in turn.
[[nodiscard]] std::uint64_t retiringBytes(TextureStreaming& st, std::uint64_t now) {
    std::erase_if(st.retiring,
                  [now](const auto& image) { return now >= image.first + rhi::kFramesInFlight; });
    std::uint64_t bytes = 0;
    for (const auto& image : st.retiring) {
        bytes += image.second;
    }
    return bytes;
}

/// Fits what the budget cannot hold whole: the tails stay, and the remaining levels go in
/// fitsBefore order while they fit into `available`. A resident level counts one rank higher, so
/// that textures about equally far from their wanted levels do not take turns.
void fitShortBudget(Renderer::Impl& r, std::uint64_t available) {
    std::uint64_t total = 0;
    std::vector<TextureStreaming::FitItem>& items = r.scratchFitItems;
    items.clear();
    r.images.forEach([&](ImageId id, ImageResource& image) {
        if (!image.streamed()) {
            return;
        }
        image.fit = image.tail;
        total += image.bytesAtTop.at(image.tail);
        for (std::uint32_t level = image.want; level < image.tail; ++level) {
            const std::uint32_t resident = level >= image.top ? 1 : 0;
            items.push_back(TextureStreaming::FitItem{.image = id,
                                                      .level = level,
                                                      .rank = level - image.want + resident,
                                                      .priority = image.hits,
                                                      .bytes = image.bytesAtTop.at(level) -
                                                               image.bytesAtTop.at(level + 1)});
        }
    });
    std::ranges::sort(items, fitsBefore);
    for (const TextureStreaming::FitItem& item : items) {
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
    std::uint64_t streamedBytes = retiringBytes(r.streaming, now);
    std::uint64_t& wantedBytes = r.streaming.stats.wantedBytes;
    r.images.forEach([&](ImageId, ImageResource& image) {
        if (!image.streamed()) {
            return;
        }
        const std::uint32_t wanted = finestAsked(image, now, kWantFrames);
        const std::uint32_t held = finestAsked(image, now, kHoldFrames);
        image.want = converge ? 0 : std::min(wanted, std::max(image.top, held));
        image.fit = image.want;
        image.hits *= kHitDecay;
        streamedBytes += image.bytesAtTop.at(image.top);
        wantedBytes += image.bytesAtTop.at(image.want);
    });
    const rhi::MemoryCategoryStats category = textureMemory(*r.device);
    const std::uint64_t others = category.used - std::min(category.used, streamedBytes);
    const std::uint64_t reserved = std::min(kMaxHeadroom, category.budget / 8) + others;
    const std::uint64_t available = category.budget - std::min(category.budget, reserved);
    if (wantedBytes > available) {
        fitShortBudget(r, available);
    }
}

/// Moves `image` towards its fit: shrinks at once, grows as far as the staged levels reach, and
/// appends the levels still to load to `requests`.
void applyFit(Renderer::Impl& r, ImageId id, ImageResource& image,
              std::vector<TextureStreaming::FitItem>& requests) {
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
    GpuStats::TextureResidency& stats = r.streaming.stats;
    stats.residentBytes += image.bytesAtTop.at(image.top);
    stats.missingMips += image.top > image.want ? image.top - image.want : 0;
    for (std::uint32_t level = image.fit; level < image.top; ++level) {
        if (!image.staged.at(level).isValid()) {
            requests.push_back(TextureStreaming::FitItem{.image = id,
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

} // namespace

void Renderer::Impl::ownSlot(ImageId image, const ImageResource& resource) {
    std::vector<TextureStreaming::SlotOwner>& owners = streaming.slotOwners;
    if (owners.size() <= resource.sampled) {
        owners.resize(resource.sampled + 1);
    }
    owners[resource.sampled] = {.image = image, .top = resource.top};
}

void Renderer::Impl::updateStreaming(const FrameDesc& frame, std::uint32_t slotIndex) {
    TextureStreaming& st = streaming;
    st.stats = {};
    st.frameStaging = 0;
    st.requests.clear();
    const std::uint64_t now = device->frameIndex();
    if (std::exchange(st.feedbackWritten.at(slotIndex), false)) {
        readFeedback(*this, device->mappedBytes(st.feedback.at(slotIndex)), now);
    }
    if (st.streamedImages == 0) {
        return;
    }
    fitLevels(*this, frame.accumulation == Accumulation::Converge, now);
    std::vector<TextureStreaming::FitItem>& requests = scratchFitRequests;
    requests.clear();
    const std::size_t pendingBefore = pendingImages.size();
    images.forEach([&](ImageId id, ImageResource& image) {
        if (image.streamed()) {
            applyFit(*this, id, image, requests);
        }
    });
    rebindMaterials(*this, std::span(pendingImages).subspan(pendingBefore));
    std::ranges::sort(requests, fitsBefore);
    for (const TextureStreaming::FitItem& r : requests) {
        st.requests.push_back(ResidencyRequest{.image = r.image, .mip = r.level, .bytes = r.bytes});
    }
}

void Renderer::Impl::resizeImage(ImageId id, ImageResource& image, std::uint32_t top) {
    const rhi::MemoryCategoryStats category = textureMemory(*device);
    if (category.used + image.bytesAtTop.at(top) > category.budget) {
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
        ++streaming.stats.failedAllocations;
        return;
    }
    PendingImage pending{.image = id, .target = *texture, .source = image.texture};
    if (top < image.top) {
        for (std::uint32_t level = top; level < image.top; ++level) {
            const rhi::BufferHandle staged = std::exchange(image.staged.at(level), {});
            pending.uploads.push_back({.staging = staged, .offset = 0, .mip = level - top});
            pending.stagings.push_back(staged);
            streaming.stats.uploadedBytes += levelBytes(image, level);
        }
        pending.targetMip = image.top - top;
        pending.keptMips = image.mipLevels - image.top;
    } else {
        streaming.stats.evictedMips += top - image.top;
        pending.sourceMip = top - image.top;
        pending.keptMips = image.mipLevels - top;
    }
    streaming.retiring.emplace_back(device->frameIndex(), image.bytesAtTop.at(image.top));
    pendingImages.push_back(std::move(pending));
    image.texture = *texture;
    image.sampled = device->sampledIndex(*texture);
    image.top = top;
    image.uploadPending = true;
    ownSlot(id, image);
}

Result<std::span<std::byte>> Renderer::Impl::stagingFor(const ResidencyRequest& request) {
    TextureStreaming& st = streaming;
    const auto it = std::ranges::find(st.requests, request);
    if (it == st.requests.end()) {
        return makeError(ErrorCode::InvalidArgument, "not a listed residency request");
    }
    if (st.reads >= kMaxStreamingReads ||
        (st.frameStaging > 0 && st.frameStaging + request.bytes > kFrameStagingBytes)) {
        return makeError(ErrorCode::OutOfMemory, "streaming reads are throttled this frame");
    }
    ImageResource& image = *images.get(request.image);
    auto staging = device->createBuffer(rhi::BufferDesc{.size = request.bytes,
                                                        .usage = rhi::BufferUsage::TransferSrc,
                                                        .location = rhi::MemoryLocation::Upload,
                                                        .category = rhi::MemoryCategory::Staging,
                                                        .debugName = "texture_staging"});
    if (!staging) {
        return std::unexpected(staging.error());
    }
    image.staged.at(request.mip) = *staging;
    image.reading |= 1U << request.mip;
    ++st.reads;
    st.frameStaging += request.bytes;
    st.requests.erase(it);
    return device->mappedBytes(*staging).first(request.bytes);
}

void Renderer::Impl::commitResidency(const ResidencyRequest& request, bool filled) {
    TextureStreaming& st = streaming;
    KAGAMI_ASSERT(st.reads > 0, "commitResidency without stagingFor");
    --st.reads;
    const auto orphan = std::ranges::find_if(st.orphans, [&request](const auto& o) {
        return o.first.image == request.image && o.first.mip == request.mip;
    });
    if (orphan != st.orphans.end()) {
        device->destroyBuffer(orphan->second);
        st.orphans.erase(orphan);
        return;
    }
    ImageResource* image = images.get(request.image);
    const std::uint32_t bit = 1U << request.mip;
    KAGAMI_ASSERT(image != nullptr && (image->reading & bit) != 0,
                  "commitResidency without stagingFor");
    image->reading &= ~bit;
    if (!filled) {
        device->destroyBuffer(std::exchange(image->staged.at(request.mip), {}));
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

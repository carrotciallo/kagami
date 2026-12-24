// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/assert.hpp>
#include <kagami/render_2d/image_store.hpp>

#include <algorithm>

namespace kagami::render_2d {
namespace {

constexpr std::uint64_t kCopyAlignment = 16; ///< Of a BC block.

} // namespace

ImageStore::~ImageStore() {
    for (const Pending& pending : pending_) {
        device_->destroyBuffer(pending.staging);
    }
    for (const auto& [name, image] : images_) {
        device_->destroyTexture(image.texture);
    }
}

Result<void> ImageStore::add(std::string_view name, const UiImageData& data) {
    std::uint64_t size = 0;
    Pending pending;
    for (const std::vector<std::byte>& mip : data.mips) {
        pending.offsets.push_back(size);
        size += (mip.size() + kCopyAlignment - 1) / kCopyAlignment * kCopyAlignment;
    }
    KAGAMI_ASSERT(size != 0, "a UI image needs texels");
    const auto texture = device_->createTexture(
        rhi::TextureDesc{.width = data.width,
                         .height = data.height,
                         .mipLevels = static_cast<std::uint32_t>(data.mips.size()),
                         .format = data.format,
                         .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::TransferDst,
                         .debugName = "ui_image"});
    if (!texture) {
        return std::unexpected(texture.error());
    }
    const auto staging =
        device_->createBuffer(rhi::BufferDesc{.size = size,
                                              .usage = rhi::BufferUsage::TransferSrc,
                                              .location = rhi::MemoryLocation::Upload,
                                              .category = rhi::MemoryCategory::Staging,
                                              .debugName = "ui_image_staging"});
    if (!staging) {
        device_->destroyTexture(*texture);
        return std::unexpected(staging.error());
    }
    const std::span<std::byte> mapped = device_->mappedBytes(*staging);
    for (std::size_t mip = 0; mip < data.mips.size(); ++mip) {
        std::ranges::copy(data.mips[mip], mapped.subspan(pending.offsets[mip]).begin());
    }
    pending.staging = *staging;
    pending.texture = *texture;

    UiImage& image = images_[std::string(name)];
    std::erase_if(pending_, [&](const Pending& old) {
        if (old.texture != image.texture) {
            return false;
        }
        device_->destroyBuffer(old.staging);
        return true;
    });
    device_->destroyTexture(image.texture);
    image = {.texture = *texture, .width = data.width, .height = data.height};
    pending_.push_back(std::move(pending));
    return {};
}

const UiImage* ImageStore::find(std::string_view name) const {
    const auto found = images_.find(name);
    return found != images_.end() ? &found->second : nullptr;
}

std::vector<rg::TextureId> ImageStore::upload(rg::RenderGraph& graph) {
    // Only now: the frame that copied them was submitted after its passes were recorded.
    std::erase_if(pending_, [this](const Pending& pending) {
        if (pending.copied) {
            device_->destroyBuffer(pending.staging);
        }
        return pending.copied;
    });
    std::vector<rg::TextureId> targets;
    if (pending_.empty()) {
        return targets;
    }
    auto pass =
        graph.addPass("ui_image_upload", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            for (Pending& pending : pending_) {
                for (std::size_t mip = 0; mip < pending.offsets.size(); ++mip) {
                    c.commands().copyBufferToTexture(pending.staging, pending.offsets[mip],
                                                     pending.texture,
                                                     static_cast<std::uint32_t>(mip));
                }
                pending.copied = true;
            }
        });
    for (const Pending& pending : pending_) {
        pass.read(graph.importBuffer(pending.staging, rg::ImportDesc{.name = "ui_image_staging"}),
                  rg::Access::TransferSrc);
        targets.push_back(
            pass.write(graph.importTexture(pending.texture, rg::ImportDesc{.name = "ui_image"}),
                       rg::Access::TransferDst));
    }
    return targets;
}

} // namespace kagami::render_2d

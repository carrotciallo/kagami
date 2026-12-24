// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/error.hpp>
#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::render_2d {

/// A resident image of the UI.
struct UiImage {
    rhi::TextureHandle texture;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

/// Texels for ImageStore::add(): straight alpha; color in an sRGB format.
struct UiImageData {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    rhi::Format format = rhi::Format::Undefined;
    std::span<const std::vector<std::byte>> mips; ///< Tightly packed, largest first.
};

/// The named images of a QuadBatcher (docs/ui.md §3.3). They stay resident.
class ImageStore {
public:
    /// The device outlives the store.
    explicit ImageStore(rhi::Device& device) : device_(&device) {}
    ~ImageStore();
    ImageStore(const ImageStore&) = delete;
    ImageStore& operator=(const ImageStore&) = delete;
    ImageStore(ImageStore&&) = delete;
    ImageStore& operator=(ImageStore&&) = delete;

    /// An image of this name is replaced. The next recorded frame uploads the texels.
    [[nodiscard]] Result<void> add(std::string_view name, const UiImageData& data);
    [[nodiscard]] const UiImage* find(std::string_view name) const;

    /// For QuadBatcher: declares the uploads of new images and returns those to read.
    [[nodiscard]] std::vector<rg::TextureId> upload(rg::RenderGraph& graph);

private:
    struct Pending {
        rhi::BufferHandle staging;
        rhi::TextureHandle texture;
        std::vector<std::uint64_t> offsets; ///< Of each mip in `staging`.
        bool copied = false;
    };
    rhi::Device* device_;
    std::map<std::string, UiImage, std::less<>> images_;
    std::vector<Pending> pending_;
};

} // namespace kagami::render_2d

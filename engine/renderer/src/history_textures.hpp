// SPDX-License-Identifier: Apache-2.0
// All-or-nothing replacement of persistent history sets (#96 A13).
#pragma once

#include "renderer_impl.hpp"

#include <array>
#include <cstddef>
#include <span>

namespace kagami::renderer {

[[nodiscard]] inline rhi::TextureDesc taauHistoryDesc(platform::Extent extent) {
    return {.width = extent.width,
            .height = extent.height,
            .format = rhi::Format::Rgba16Float,
            .usage = rhi::TextureUsage::Storage | rhi::TextureUsage::Sampled,
            .category = rhi::MemoryCategory::TransientTargets,
            .debugName = "taau_history"};
}

/// Retires `textures` and resets their entries. Returns whether any of them was live.
inline bool retireHistoryTextures(rhi::Device& device, std::span<HistoryTexture> textures) {
    bool live = false;
    for (HistoryTexture& entry : textures) {
        live = live || entry.texture.isValid();
        device.destroyTexture(entry.texture);
        entry = {};
    }
    return live;
}

/// Lets the old set's retirement complete before the other mode's set is charged: an accumulation
/// mode switch then needs one set inside the category budget, not two (#119). Resizes go through
/// Renderer::Impl::releaseExtentTargets().
[[nodiscard]] inline Result<void> drainRetired(rhi::Device& device, bool retired) {
    if (!retired) {
        return {};
    }
    return device.waitIdle();
}

/// Creates `describe(i)` for every i, or nothing: a failure retires the partial set, so the
/// caller's set stays empty and a retry allocates again.
template <std::size_t N, typename Describe>
[[nodiscard]] Result<std::array<HistoryTexture, N>> allocateHistoryTextures(rhi::Device& device,
                                                                            Describe describe) {
    std::array<HistoryTexture, N> next{};
    for (std::size_t i = 0; i < next.size(); ++i) {
        auto texture = device.createTexture(describe(i));
        if (!texture) {
            retireHistoryTextures(device, next);
            return std::unexpected(texture.error());
        }
        next.at(i).texture = *texture;
    }
    return next;
}

} // namespace kagami::renderer

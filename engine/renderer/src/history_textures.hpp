// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "renderer_impl.hpp"

#include <array>
#include <cstddef>
#include <span>

namespace kagami::renderer {

inline void retireHistoryTextures(rhi::Device& device, std::span<const HistoryTexture> textures) {
    for (const auto& entry : textures) {
        device.destroyTexture(entry.texture);
    }
}

// Leave publication and retirement of the old set to the caller.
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

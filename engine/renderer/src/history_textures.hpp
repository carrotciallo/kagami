// SPDX-License-Identifier: Apache-2.0
// All-or-nothing replacement of persistent history sets (#96 A13).
#pragma once

#include "renderer_impl.hpp"

#include <array>
#include <cstddef>
#include <span>

namespace kagami::renderer {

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

/// Lets the old set's retirement complete before its replacement is charged. A resize then
/// needs one set inside the category budget, not two (#96 A13, #119). Replacements happen on
/// resizes and mode switches only, so the drain does not reach the steady state.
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

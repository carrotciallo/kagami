// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/assert.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/ktx2.hpp>

namespace kagami::runtime {

[[nodiscard]] inline rhi::Format formatOf(TextureFormat format) {
    switch (format) {
    case TextureFormat::Bc7Unorm:
        return rhi::Format::Bc7Unorm;
    case TextureFormat::Bc7Srgb:
        return rhi::Format::Bc7Srgb;
    case TextureFormat::Bc6hUfloat:
        return rhi::Format::Bc6hUfloat;
    }
    KAGAMI_ASSERT(false, "unknown texture format");
    return rhi::Format::Bc7Srgb;
}

} // namespace kagami::runtime

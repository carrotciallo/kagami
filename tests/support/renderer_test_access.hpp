// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "renderer_impl.hpp"

#include <doctest/doctest.h>

#include <cstdint>

namespace kagami::renderer {

struct RendererTestAccess {
    /// The finest level of `id` in GPU memory; 0 is the whole image.
    [[nodiscard]] static std::uint32_t topLevel(const Renderer& renderer, ImageId id) {
        const auto* image = renderer.impl_->images.get(id);
        REQUIRE(image != nullptr);
        return image->top;
    }

    /// Host bytes retained solely for the first emissive use, including spare capacity.
    [[nodiscard]] static std::uint64_t emitterGeometryBytes(const Renderer& renderer, MeshId id) {
        const auto* mesh = renderer.impl_->meshes.get(id);
        REQUIRE(mesh != nullptr);
        return (mesh->positions.capacity() * sizeof(Vec3)) +
               (mesh->indices.capacity() * sizeof(std::uint32_t));
    }

    [[nodiscard]] static std::uint64_t emitterRebuilds(const Renderer& renderer) {
        return renderer.impl_->emitterTable.rebuilds;
    }
    /// Unchanged from one frame to the next: ReSTIR DI reuses the reservoirs.
    [[nodiscard]] static std::uint64_t emitterKey(const Renderer& renderer) {
        return renderer.impl_->emitterTable.key;
    }

    [[nodiscard]] static std::uint32_t materialCount(const Renderer& renderer) {
        return renderer.impl_->materials.size();
    }
};

} // namespace kagami::renderer

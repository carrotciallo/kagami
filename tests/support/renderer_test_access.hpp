// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "renderer_impl.hpp"

#include <doctest/doctest.h>

#include <cstdint>

namespace kagami::renderer {

struct RendererTestAccess {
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
};

} // namespace kagami::renderer

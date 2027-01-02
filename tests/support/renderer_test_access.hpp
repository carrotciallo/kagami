// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "renderer_impl.hpp"

#include <kagami/core/hash.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace kagami::renderer {

struct RendererTestAccess {
    /// An unfiltered fallback frame cannot establish the quality of OIDN.
    static void requireOidn(const Renderer& renderer) {
        REQUIRE(renderer.impl_->neural());
        REQUIRE(renderer.impl_->networkUpscaled);
    }

    /// The finest level of `id` in GPU memory; 0 is the whole image.
    [[nodiscard]] static std::uint32_t topLevel(const Renderer& renderer, ImageId id) {
        const auto* image = renderer.impl_->images.get(id);
        REQUIRE(image != nullptr);
        return image->top;
    }

    /// Static batches that this frame traces in place of their members.
    [[nodiscard]] static std::size_t tracedBatches(const Renderer& renderer) {
        return static_cast<std::size_t>(
            std::ranges::count_if(renderer.impl_->staticBatches.batches, [](const StaticBatch& b) {
                return b.level.state != BlasState::Absent;
            }));
    }
    [[nodiscard]] static std::size_t batchMembers(const Renderer& renderer) {
        return renderer.impl_->staticBatches.members.size();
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
    /// Unchanged from one frame to the next while no emitter does.
    [[nodiscard]] static std::uint64_t emitterKey(const Renderer& renderer) {
        return renderer.impl_->emitterTable.key;
    }

    [[nodiscard]] static std::pair<std::uint64_t, std::uint64_t>
    materialHashes(const Renderer& renderer) {
        const auto& impl = *renderer.impl_;
        return {hash64(std::as_bytes(std::span(impl.scratchMaterials))),
                hash64(std::as_bytes(std::span(impl.scratchMaterialExtensions)))};
    }

    /// The old per-frame material gather, used for reference in the test only.
    static void rebuildMaterialTables(const Renderer& renderer,
                                      std::vector<gpu::MaterialRecord>& records,
                                      std::vector<gpu::MaterialExtension>& extensions) {
        const auto& impl = *renderer.impl_;
        records.assign(impl.materialCount, {});
        extensions.assign(impl.materialCount, {});
        impl.materials.forEach([&](MaterialId id, const auto& m) {
            records[id.index()] = m.record;
            extensions[id.index()] = m.extension;
        });
    }

    [[nodiscard]] static std::uint32_t materialCount(const Renderer& renderer) {
        return renderer.impl_->materials.size();
    }
};

} // namespace kagami::renderer

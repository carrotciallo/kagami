// SPDX-License-Identifier: Apache-2.0
// Environment maps (docs/rendering.md §4.4): the image and the table that light sampling reads.
#include <kagami/core/assert.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <cstddef>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::runtime {

Result<EnvironmentAsset> AssetLibrary::loadEnvironment(renderer::Renderer& renderer,
                                                       const Guid& guid) {
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    const auto loaded = environments_.find(guid);
    // One that the cook removed is kept as it is, like the rest of the library.
    if (loaded == environments_.end() ||
        (entry != nullptr && loaded->second.hash != Manifest::hashOf(*entry))) {
        if (entry == nullptr) {
            return makeError(ErrorCode::NotFound,
                             "environment map not in the manifest: " + toString(guid));
        }
        auto map = readArtifact(directory_, *entry, cooked::AssetType::Environment)
                       .and_then([](const std::vector<std::byte>& bytes) {
                           return readCookedEnvironment(bytes);
                       });
        if (!map) {
            return std::unexpected(map.error());
        }
        const std::vector<std::byte> texels = renderer::environmentTable(map->weights);
        auto table = renderer.addImage(renderer::ImageData{.width = gpu::kEnvironmentTableWidth,
                                                           .height = gpu::kEnvironmentTableHeight,
                                                           .format = rhi::Format::Rgba32Float,
                                                           .mips = std::span(&texels, 1),
                                                           .name = Manifest::nameOf(*entry)});
        if (!table) {
            return std::unexpected(table.error());
        }
        if (loaded != environments_.end()) {
            const Result<void> removed = renderer.removeImage(loaded->second.table);
            KAGAMI_ASSERT(removed.has_value(), "the library has its own tables");
        }
        environments_[guid] = {.hash = Manifest::hashOf(*entry),
                               .image = map->image,
                               .table = *table,
                               .radianceScale = map->radianceScale};
    }
    const EnvironmentMap& map = environments_.at(guid);
    return loadImage(renderer, map.image).transform([&](renderer::ImageId image) {
        return EnvironmentAsset{
            .image = image, .table = map.table, .radianceScale = map.radianceScale};
    });
}

} // namespace kagami::runtime

// SPDX-License-Identifier: Apache-2.0
#include "cook_navigation.hpp"

#include "output.hpp"

#include <kagami/core/log.hpp>
#include <kagami/runtime/nav_tiles.hpp>
#include <kagami/runtime/simulation_library.hpp>
#include <kagami/runtime/world.hpp>

#include <filesystem>
#include <system_error>
#include <utility>

namespace kagami::cooker {

Result<void> cookNavigation(const CookOptions& options, const runtime::Manifest& manifest,
                            bool changed) {
    const std::filesystem::path path = options.outDir / runtime::kNavTilesFile;
    std::error_code error;
    if (!changed && std::filesystem::exists(path, error)) {
        return {};
    }
    auto library = runtime::SimulationLibrary::open(options.outDir);
    if (!library) {
        return std::unexpected(library.error());
    }
    runtime::NavTiles tiles;
    for (const runtime::cooked::ManifestEntry& entry : manifest.entries) {
        if (entry.type != runtime::cooked::AssetType::Scene) {
            continue;
        }
        const auto scene = library->prefab(entry.guid);
        if (scene && (*scene)->resource<runtime::Navigation>().active == 0) {
            continue;
        }
        const auto world =
            scene.and_then([&](const runtime::Registry* registry) -> Result<runtime::World> {
                return runtime::World::create(*registry, options.jobs, &*library);
            });
        if (!world) {
            logWarn("no navigation tiles for {}: {}", runtime::Manifest::nameOf(entry),
                    world.error().message);
            continue;
        }
        tiles.merge(world->navTiles());
    }
    return writeIfChanged(path, runtime::writeNavTiles(tiles));
}

} // namespace kagami::cooker

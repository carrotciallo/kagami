// SPDX-License-Identifier: Apache-2.0
#pragma once

// The cooked Mirror-0 room for GPU suites, from the build tree's cook of assets/mirror0 (the
// assets.mirror0.cook ctest fixture).

#include "renderer_fixtures.hpp"

#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

namespace kagami::test {

/// Opens the cooked Mirror-0 assets into `assets` and returns the room's scene placed at `origin`.
[[nodiscard]] inline runtime::Registry
loadMirror0(renderer::Renderer& renderer, runtime::AssetLibrary& assets, const Vec3d& origin = {}) {
    assets = value(runtime::AssetLibrary::open(KAGAMI_MIRROR0_ASSET_DIR), "AssetLibrary::open");
    const runtime::cooked::ManifestEntry* entry = assets.manifest().findByName("mirror0");
    REQUIRE(entry != nullptr);
    runtime::Registry scene = value(assets.loadScene(renderer, entry->guid), "loadScene");
    runtime::translateScene(scene, origin);
    return scene;
}

} // namespace kagami::test

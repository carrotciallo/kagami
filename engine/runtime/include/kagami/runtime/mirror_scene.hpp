// SPDX-License-Identifier: Apache-2.0
#pragma once

// The Mirror-0 test room (docs/prototype.md §2): a closed room with one window, glTF sample
// models on plinths, one model spun by the fixed-step simulation, and one light of each kind.

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/world.hpp>

#include <string_view>

namespace kagami::runtime {

struct MirrorSceneDesc {
    std::string_view
        modelDirectory; ///< Holds BoomBox.glb, Lantern.glb, WaterBottle.glb, Avocado.glb.
    Vec3d origin;       ///< World offset of the whole room (A11: 100 km).
};

/// Rotation taking unit vector `from` onto unit vector `to` (shortest arc).
[[nodiscard]] Quat rotationBetween(const Vec3& from, const Vec3& to);

/// Uploads the room's assets and returns its initial scene state.
[[nodiscard]] Result<SceneState> loadMirrorScene(renderer::Renderer& renderer, AssetLibrary& assets,
                                                 const MirrorSceneDesc& desc);

} // namespace kagami::runtime

// SPDX-License-Identifier: Apache-2.0
#pragma once

// The keys of glTF animation samplers as linear segments (docs/animation.md §3).

#include <kagami/core/error.hpp>

#include <array>
#include <vector>

struct cgltf_animation_sampler; // NOLINT(readability-identifier-naming): cgltf's C type name.

namespace kagami::cooker {

struct AnimationKey {
    float time = 0.0F;
    std::array<float, 4> value{}; ///< A unit quaternion, or three components and 0.
};

/// The keys of `sampler` in strictly ascending order, with extra ones where linear interpolation
/// would leave the curve: steps, cubic splines and wide rotations.
[[nodiscard]] Result<std::vector<AnimationKey>> linearKeys(const cgltf_animation_sampler& sampler,
                                                           bool rotation);

} // namespace kagami::cooker

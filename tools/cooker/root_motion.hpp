// SPDX-License-Identifier: Apache-2.0
#pragma once

// Root motion of clips (docs/gameplay.md §6.1).

#include <kagami/animation/animation_set.hpp>
#include <kagami/core/error.hpp>

#include <ozz/animation/offline/raw_animation.h>

#include <span>
#include <vector>

namespace kagami::cooker {

/// Takes the motion over the ground out of the last of `tracks` and returns it. `tracks` are a
/// joint and its ancestors, from the root on, with at least a key for every property.
[[nodiscard]] Result<std::vector<animation::GroundMotion>>
extractRootMotion(std::span<ozz::animation::offline::RawAnimation::JointTrack* const> tracks,
                  float duration);

} // namespace kagami::cooker

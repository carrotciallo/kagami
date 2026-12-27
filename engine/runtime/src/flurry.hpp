// SPDX-License-Identifier: Apache-2.0
#pragma once

// Where the copies of a Flurry are (docs/rendering.md §9.6).

#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/components.hpp>

#include <cstdint>
#include <vector>

namespace kagami::runtime {

/// A copy at one time and at an earlier one.
struct FlurryCopy {
    renderer::Placement current;
    renderer::Placement previous;
};

/// The copies of `flurry`, whose box is `box`, at `time` and at `previousTime` (simulation
/// seconds). They depend on nothing else, so a replay shows the same ones. A copy that leaves the
/// box comes in on the other side; its previous placement is where it would have come from.
void placeFlurry(const Flurry& flurry, const Transform& box, double time, double previousTime,
                 std::vector<FlurryCopy>& out);

} // namespace kagami::runtime

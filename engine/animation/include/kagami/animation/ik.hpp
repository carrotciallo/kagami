// SPDX-License-Identifier: Apache-2.0
#pragma once

// Inverse kinematics on a pose (docs/gameplay.md §6.3): chains of two bones that reach a point, and
// feet that stand on uneven ground. All positions are in the space of the model.

#include <kagami/core/math.hpp>
#include <kagami/shader_lib/types.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace kagami::animation {

/// Two bones, such as an upper arm and a forearm.
struct IkChain {
    std::string name; ///< Unique in the model.
    /// Shoulder, elbow and hand: each is below the one before it, not always directly.
    std::array<std::uint16_t, 3> joints{};
    Vec3 pole; ///< Unit: where the middle joint goes when the chain is straight.
    /// Set when the chain is a leg: the height of its last joint over the sole, meters.
    std::optional<float> foot;
};

struct IkRig {
    std::uint16_t hips = 0; ///< Above every leg; meaningless without one.
    std::vector<IkChain> chains;
};

/// Where the ground is under a foot.
struct Foothold {
    std::uint32_t chain = 0; ///< A leg.
    Vec3 ground;
    Vec3 normal; ///< Unit.
};

/// The joints of a skeleton in a pose. Each joint comes after its parent and is followed by all
/// joints below it.
struct JointTree {
    std::span<gpu::Float3x4> joints;
    std::span<const std::int16_t> parents; ///< -1 without one.
};

[[nodiscard]] Vec3 originOf(const gpu::Float3x4& joint) noexcept;

/// Turns the two bones of `chain` so that its last joint goes to the point `weight` of the way
/// from where it is to `target`, or as near as the bones reach. The middle joint bends to the side
/// where it was.
void reach(const JointTree& tree, const IkChain& chain, const Vec3& target, float weight);

/// Puts the soles of the legs in `footholds` on the ground, each as high over it as the pose has
/// it over the plane y = 0, turns the feet to the ground's normal and lowers the hips by what the
/// deepest foot needs. `weight` in [0, 1] is how much of all this happens.
void plantFeet(const JointTree& tree, const IkRig& rig, std::span<const Foothold> footholds,
               float weight);

} // namespace kagami::animation

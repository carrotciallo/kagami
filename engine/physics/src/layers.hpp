// SPDX-License-Identifier: Apache-2.0
#pragma once

// Collision groups as Jolt object layers (docs/physics.md §2.2): a layer holds the body's groups,
// the groups it collides with and whether it moves. Every filter is a pure function of its
// arguments, so there is no layer table to save with the world state.

#include "jolt.hpp"

#include <kagami/physics/world.hpp>

namespace kagami::physics::layers {

static_assert(sizeof(JPH::ObjectLayer) == 4, "Jolt must be built with OBJECT_LAYER_BITS=32");

inline constexpr JPH::uint kMaskShift = 15;
inline constexpr JPH::ObjectLayer kMovingBit = JPH::ObjectLayer{1} << 30U;
inline constexpr JPH::BroadPhaseLayer kStaticTree{0};
inline constexpr JPH::BroadPhaseLayer kMovingTree{1};

[[nodiscard]] constexpr JPH::ObjectLayer make(const CollisionGroups& groups, bool moving) {
    return groups.groups | (groups.collidesWith << kMaskShift) | (moving ? kMovingBit : 0U);
}

class Trees final : public JPH::BroadPhaseLayerInterface {
public:
    [[nodiscard]] JPH::uint GetNumBroadPhaseLayers() const override { return 2; }
    [[nodiscard]] JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer layer) const override {
        return (layer & kMovingBit) != 0 ? kMovingTree : kStaticTree;
    }
#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    [[nodiscard]] const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer layer) const override {
        return layer == kMovingTree ? "moving" : "static";
    }
#endif
};

/// Static bodies never look for other static bodies.
class TreeFilter final : public JPH::ObjectVsBroadPhaseLayerFilter {
public:
    [[nodiscard]] bool ShouldCollide(JPH::ObjectLayer layer,
                                     JPH::BroadPhaseLayer tree) const override {
        return (layer & kMovingBit) != 0 || tree == kMovingTree;
    }
};

/// Each side's groups must be in the other's mask.
class PairFilter final : public JPH::ObjectLayerPairFilter {
public:
    [[nodiscard]] bool ShouldCollide(JPH::ObjectLayer a, JPH::ObjectLayer b) const override {
        return (a & (b >> kMaskShift) & kAllGroups) != 0 &&
               (b & (a >> kMaskShift) & kAllGroups) != 0;
    }
};

} // namespace kagami::physics::layers

// SPDX-License-Identifier: Apache-2.0
#pragma once

// A cook output that holds colliders, physics materials and the assets of motion_fixture.hpp,
// written without the cooker. Aborts when it cannot be written.

#include "cook_output.hpp"
#include "motion_fixture.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/physics/collider.hpp>
#include <kagami/runtime/cooked_collision.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/simulation_library.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace kagami::test {

inline constexpr Guid kHull{.high = 1, .low = 1};  ///< A 2 x 1 x 1 m box about its origin.
inline constexpr Guid kSheet{.high = 1, .low = 2}; ///< A 20 x 20 m mesh square facing +Y.
inline constexpr Guid kIce{.high = 2, .low = 1};   ///< Friction 0, surface "ice".
inline constexpr Guid kRubber{.high = 2,
                              .low = 2}; ///< Friction 1, restitution 0.5, surface "rubber".
inline constexpr Guid kIceSheet{.high = 1, .low = 3};  ///< kSheet with kIce in its slot.
inline constexpr Guid kDangling{.high = 1, .low = 4};  ///< A hull whose material is missing.
inline constexpr Guid kDumbbell{.high = 1, .low = 5};  ///< Two unit cubes, 1 m apart, along X.
inline constexpr Guid kCrates{.high = 3, .low = 1};    ///< A prefab: two crates on a hinge.
inline constexpr Guid kNoPhysics{.high = 9, .low = 9}; ///< Not in the manifest.

class CollisionAssets {
public:
    /// Writes the assets above into `directory`; `iceFriction` changes the content of kIce.
    explicit CollisionAssets(std::filesystem::path directory, float iceFriction = 0.0F)
        : output_(std::move(directory)) {
        using runtime::cooked::AssetType;
        const std::vector<std::byte> hull = hullStream();
        const std::vector<std::byte> sheet = sheetStream();
        const auto material = [](float friction, float restitution,
                                 const std::array<char, 64>& surface) {
            return runtime::writeCookedPhysicsMaterial(
                {.friction = friction, .restitution = restitution, .surface = surface});
        };
        // In GUID order.
        output_.add(kHull, AssetType::Collider,
                    runtime::writeCookedCollider({.materials = {Guid{}}, .stream = hull}));
        output_.add(kSheet, AssetType::Collider,
                    runtime::writeCookedCollider({.materials = {Guid{}}, .stream = sheet}));
        output_.add(kIceSheet, AssetType::Collider,
                    runtime::writeCookedCollider({.materials = {kIce}, .stream = sheet}),
                    std::array{kIce});
        output_.add(kDangling, AssetType::Collider,
                    runtime::writeCookedCollider({.materials = {kNoPhysics}, .stream = hull}));
        output_.add(
            kDumbbell, AssetType::Collider,
            runtime::writeCookedCollider({.materials = {kRubber}, .stream = dumbbellStream()}),
            std::array{kRubber});
        output_.add(kIce, AssetType::PhysicsMaterial, material(iceFriction, 0.0F, {"ice"}));
        output_.add(kRubber, AssetType::PhysicsMaterial, material(1.0F, 0.5F, {"rubber"}));
        output_.add(kCrates, AssetType::Scene, crates());
        addMotion(output_);
        output_.finish();
    }

    /// Worlds keep a pointer to the library, so it gets a stable address.
    [[nodiscard]] std::unique_ptr<runtime::SimulationLibrary> open() const {
        return output_.open();
    }

private:
    /// A box from x = `from` to `to`, 1 m wide and high.
    static physics::HullSource hull(float from, float to) {
        physics::HullSource box;
        for (std::uint32_t i = 0; i < 8; ++i) {
            box.points.push_back({(i & 1U) != 0 ? to : from, (i & 2U) != 0 ? 0.5F : -0.5F,
                                  (i & 4U) != 0 ? 0.5F : -0.5F});
        }
        return box;
    }

    static std::vector<std::byte> crates() {
        const auto scene = runtime::parseSceneJson(std::format(
            R"({{"schema_version": {}, "entities": [
                {{"id": 1, "components": {{"Name": {{"value": "crate"}}, "ScriptState": {{}}, "Transform": {{}},
                    "RigidBody": {{"motion": "Dynamic", "halfExtents": [0.3, 0.3, 0.3]}}}}}},
                {{"id": 2, "components": {{"Name": {{"value": "partner"}}, "Transform": {{"position": [0.7, 0, 0]}},
                    "RigidBody": {{"motion": "Dynamic", "halfExtents": [0.3, 0.3, 0.3]}}}}}},
                {{"id": 3, "components": {{"Name": {{"value": "bolt"}}, "Joint": {{"a": 1, "b": 2, "kind": "Hinge",
                    "anchorA": [0.35, 0, 0], "anchorB": [-0.35, 0, 0], "axisA": [0, 1, 0],
                    "normalA": [1, 0, 0], "axisB": [0, 1, 0], "normalB": [1, 0, 0]}}}}}}]}})",
            runtime::kSchemaVersion));
        KAGAMI_ASSERT(scene.has_value(), "fixture prefab does not parse");
        return runtime::writeCookedScene(*scene);
    }

    static std::vector<std::byte> dumbbellStream() {
        const std::array cubes{hull(-1.5F, -0.5F), hull(0.5F, 1.5F)};
        auto cooked = physics::cookHullCollider(cubes, 1);
        KAGAMI_ASSERT(cooked.has_value(), "fixture collider does not cook");
        return std::move(cooked->stream);
    }

    static std::vector<std::byte> hullStream() {
        const physics::HullSource box = hull(-1.0F, 1.0F);
        auto cooked = physics::cookHullCollider(std::span(&box, 1), 1);
        KAGAMI_ASSERT(cooked.has_value(), "fixture collider does not cook");
        return std::move(cooked->stream);
    }

    static std::vector<std::byte> sheetStream() {
        constexpr std::array<Vec3, 4> kCorners{{{-10.0F, 0.0F, -10.0F},
                                                {-10.0F, 0.0F, 10.0F},
                                                {10.0F, 0.0F, 10.0F},
                                                {10.0F, 0.0F, -10.0F}}};
        constexpr std::array<std::uint32_t, 6> kIndices{0, 1, 2, 0, 2, 3};
        constexpr std::array<std::uint32_t, 2> kSlots{0, 0};
        auto cooked = physics::cookMeshCollider(kCorners, kIndices, kSlots, 1);
        KAGAMI_ASSERT(cooked.has_value(), "fixture collider does not cook");
        return std::move(cooked->stream);
    }

    CookOutput output_;
};

} // namespace kagami::test

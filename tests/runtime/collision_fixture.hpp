// SPDX-License-Identifier: Apache-2.0
#pragma once

// A cook output that holds colliders and physics materials, written without the cooker. Aborts when
// it cannot be written.

#include <kagami/core/assert.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/physics/collider.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/collision_library.hpp>
#include <kagami/runtime/cooked_collision.hpp>
#include <kagami/runtime/manifest.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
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
inline constexpr Guid kNoPhysics{.high = 9, .low = 9}; ///< Not in the manifest.

class CollisionAssets {
public:
    /// Writes the assets above into `directory`; `iceFriction` changes the content of kIce.
    explicit CollisionAssets(std::filesystem::path directory, float iceFriction = 0.0F)
        : directory_(std::move(directory)) {
        using runtime::cooked::AssetType;
        const std::vector<std::byte> hull = hullStream();
        const std::vector<std::byte> sheet = sheetStream();
        const auto material = [](float friction, float restitution,
                                 const std::array<char, 64>& surface) {
            return runtime::writeCookedPhysicsMaterial(
                {.friction = friction, .restitution = restitution, .surface = surface});
        };
        // In GUID order.
        add(kHull, AssetType::Collider,
            runtime::writeCookedCollider({.materials = {Guid{}}, .stream = hull}));
        add(kSheet, AssetType::Collider,
            runtime::writeCookedCollider({.materials = {Guid{}}, .stream = sheet}));
        add(kIceSheet, AssetType::Collider,
            runtime::writeCookedCollider({.materials = {kIce}, .stream = sheet}), kIce);
        add(kDangling, AssetType::Collider,
            runtime::writeCookedCollider({.materials = {kNoPhysics}, .stream = hull}));
        add(kDumbbell, AssetType::Collider,
            runtime::writeCookedCollider({.materials = {kRubber}, .stream = dumbbellStream()}),
            kRubber);
        add(kIce, AssetType::PhysicsMaterial, material(iceFriction, 0.0F, {"ice"}));
        add(kRubber, AssetType::PhysicsMaterial, material(1.0F, 0.5F, {"rubber"}));
        write("manifest.bin", runtime::writeManifest(manifest_));
    }

    /// Worlds keep a pointer to the library, so it gets a stable address.
    [[nodiscard]] std::unique_ptr<runtime::CollisionLibrary> open() const {
        auto library = runtime::CollisionLibrary::open(directory_);
        KAGAMI_ASSERT(library.has_value(), "fixture library does not open");
        return std::make_unique<runtime::CollisionLibrary>(std::move(*library));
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

    void add(const Guid& guid, runtime::cooked::AssetType type, std::span<const std::byte> bytes,
             const Guid& dependency = {}) {
        const Hash128 hash = hash128(bytes);
        runtime::cooked::ManifestEntry entry{
            .guid = guid,
            .type = type,
            .dependencyOffset = static_cast<std::uint32_t>(manifest_.dependencies.size()),
            .contentHash = {hash.high, hash.low},
            .size = bytes.size()};
        if (!dependency.isNull()) {
            entry.dependencyCount = 1;
            manifest_.dependencies.push_back(dependency);
        }
        const std::string path = toString(guid) + ".bin";
        std::ranges::copy(path, entry.path.begin());
        manifest_.entries.push_back(entry);
        write(path, bytes);
    }

    void write(const std::string& name, std::span<const std::byte> bytes) const {
        KAGAMI_ASSERT(platform::writeFileAtomic(directory_ / name, bytes).has_value(),
                      "fixture asset cannot be written");
    }

    std::filesystem::path directory_;
    runtime::Manifest manifest_;
};

} // namespace kagami::test

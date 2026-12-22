// SPDX-License-Identifier: Apache-2.0
#pragma once

// Cooked colliders and physics materials by GUID (docs/physics.md §3.3). Needs no renderer. Each
// asset is loaded once, when a command or scene first names it, and shared by every body of every
// World opened with this library. Nothing is hot-reloaded: replacing a shape between two ticks
// would be an edit outside the journal. Not thread-safe: use it, and the worlds that hold it,
// from one thread at a time.

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/physics/collider.hpp>
#include <kagami/physics/world.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/manifest.hpp>

#include <filesystem>
#include <map>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::runtime {

/// An asset with the content it had.
struct AssetVersion {
    Guid guid;
    Hash128 hash;
};

class CollisionLibrary {
public:
    /// Reads `<directory>/manifest.bin`.
    [[nodiscard]] static Result<CollisionLibrary> open(std::filesystem::path directory);

    /// The collider or material `guid`, loaded now if it is not resident. The pointers stay valid
    /// as long as the library. Errors name the asset.
    [[nodiscard]] Result<const physics::Collider*> collider(const Guid& guid);
    [[nodiscard]] Result<const cooked::PhysicsMaterial*> material(const Guid& guid);
    /// The resident collider `guid`, or null.
    [[nodiscard]] const physics::Collider* findCollider(const Guid& guid) const noexcept;

    /// The surface name of the resident material `guid`, or an empty view.
    [[nodiscard]] std::string_view surfaceName(const Guid& guid) const noexcept;

    /// Every collider and material that the bodies of `registry` use and every material that
    /// `contacts` name, whose bodies may be gone, sorted by GUID.
    [[nodiscard]] std::vector<AssetVersion>
    versions(const Registry& registry, std::span<const physics::ContactEvent> contacts) const;
    /// Fails, naming the first asset whose content in this library is not that of `versions`.
    [[nodiscard]] Result<void> check(std::span<const AssetVersion> versions) const;

private:
    [[nodiscard]] Result<const cooked::ManifestEntry*> find(const Guid& guid) const;

    std::filesystem::path directory_;
    Manifest manifest_;
    std::map<Guid, physics::Collider> colliders_;
    std::map<Guid, cooked::PhysicsMaterial> materials_;
};

} // namespace kagami::runtime

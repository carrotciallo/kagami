// SPDX-License-Identifier: Apache-2.0
#pragma once

// The cooked assets that ticks read, by GUID: colliders and physics materials (docs/physics.md
// §3.3), prefabs, scripts, clips, motion graphs and sequences (docs/gameplay.md §2). Needs no
// renderer. Each asset is loaded once, when a command, scene or script first names it, and shared
// by every World opened with this library. Nothing is hot-reloaded: replacing an asset between two
// ticks would be an edit outside the journal. Not thread-safe: use it, and the worlds that hold it,
// from one thread at a time.

#include <kagami/animation/animation_set.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/physics/collider.hpp>
#include <kagami/physics/world.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/manifest.hpp>
#include <kagami/runtime/motion_graph.hpp>
#include <kagami/runtime/nav_tiles.hpp>
#include <kagami/runtime/timeline.hpp>

#include <cstddef>
#include <filesystem>
#include <map>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::runtime {

/// An asset with the content it had.
struct AssetVersion {
    Guid guid;
    Hash128 hash;
};

class SimulationLibrary {
public:
    /// Reads `<directory>/manifest.bin`, and `navmesh.bin` if there is a good one.
    [[nodiscard]] static Result<SimulationLibrary> open(std::filesystem::path directory);

    /// The collider or material `guid`, loaded now if it is not resident. The pointers stay valid
    /// as long as the library. Errors name the asset.
    [[nodiscard]] Result<const physics::Collider*> collider(const Guid& guid);
    [[nodiscard]] Result<const cooked::PhysicsMaterial*> material(const Guid& guid);
    /// The resident collider `guid`, or null.
    [[nodiscard]] const physics::Collider* findCollider(const Guid& guid) const noexcept;

    /// The scene `guid` as a prefab: it has an entity, its components are valid, and the assets
    /// that ticks need for them are resident.
    [[nodiscard]] Result<const Registry*> prefab(const Guid& guid);
    /// Loads the scenes, scripts and sequences that the scene `guid` depends on: those of its
    /// entities and those that its meta preloads. prefab() does so too.
    [[nodiscard]] Result<void> preload(const Guid& guid);
    [[nodiscard]] bool isScene(const Guid& guid) const;
    /// The GUIDs of the resident prefabs, ascending.
    [[nodiscard]] auto prefabs() const { return std::views::keys(prefabs_); }
    [[nodiscard]] std::size_t prefabCount() const noexcept { return prefabs_.size(); }
    /// The source of the script `guid`, which compiles.
    [[nodiscard]] Result<const std::string*> script(const Guid& guid);

    /// The skeleton and clips of the model `guid`, or null for a rigid one.
    [[nodiscard]] Result<const animation::AnimationSet*> animation(const Guid& model);
    [[nodiscard]] Result<const MotionGraph*> motionGraph(const Guid& guid);
    [[nodiscard]] Result<const Timeline*> timeline(const Guid& guid);
    /// Makes `timeline`, which is valid, stand for this sequence until reload() brings a new one:
    /// what an editor plays before it saves. No world may tick meanwhile.
    void editTimeline(const Guid& guid, Timeline timeline);
    /// Those that are resident, or null.
    [[nodiscard]] const animation::AnimationSet* findAnimation(const Guid& model) const noexcept;
    [[nodiscard]] const MotionGraph* findMotionGraph(const Guid& guid) const noexcept;
    [[nodiscard]] const Timeline* findTimeline(const Guid& guid) const noexcept;

    /// The cooked navigation tile `key`, or null.
    [[nodiscard]] const std::vector<std::byte>* findNavTile(const Hash128& key) const noexcept;
    /// Of the asset `guid` in the manifest; zero when it is not there.
    [[nodiscard]] Hash128 contentHash(const Guid& guid) const noexcept;

    /// The surface name of the resident material `guid`, or an empty view.
    [[nodiscard]] std::string_view surfaceName(const Guid& guid) const noexcept;

    /// Every collider and material that the bodies of `registry` use, every material that
    /// `contacts` name, whose bodies may be gone, and every other resident asset, sorted by
    /// GUID.
    [[nodiscard]] std::vector<AssetVersion>
    versions(const Registry& registry, std::span<const physics::ContactEvent> contacts) const;
    /// Fails, naming the first asset whose content in this library is not that of `versions`.
    [[nodiscard]] Result<void> check(std::span<const AssetVersion> versions) const;

    /// Checks `manifest.bin` on disk and reloads any cached scripts, prefabs, motion graphs,
    /// timelines, colliders, physics materials, and animations whose content hash changed.
    /// Returns the number of cached assets reloaded. For editor live-preview and hot-reload only;
    /// never call during deterministic replay.
    [[nodiscard]] Result<std::size_t> reload();

private:
    /// Makes the scenes and those they depend on resident, all or none.
    [[nodiscard]] Result<void> loadPrefabs(std::vector<Guid> guids);
    /// Loads the scripts and sequences that `scene` depends on and adds the scenes to `scenes`.
    [[nodiscard]] Result<void> preload(const cooked::ManifestEntry& scene,
                                       std::vector<Guid>& scenes);
    [[nodiscard]] Result<Registry> readPrefab(const cooked::ManifestEntry& entry);
    /// Loads what ticks need for `entity` of a prefab.
    [[nodiscard]] Result<void> loadAssets(const Registry& prefab, Entity entity);
    [[nodiscard]] Result<const cooked::ManifestEntry*> find(const Guid& guid) const;
    /// The .kanim of the model, or null.
    [[nodiscard]] const cooked::ManifestEntry*
    animationOf(const cooked::ManifestEntry& model) const;

    std::filesystem::path directory_;
    Manifest manifest_;
    Hash128 manifestHash_;
    std::map<Guid, physics::Collider> colliders_;
    std::map<Guid, cooked::PhysicsMaterial> materials_;
    std::map<Guid, Registry> prefabs_;
    std::map<Guid, std::string> scripts_;
    std::vector<std::pair<Guid, Guid>> animationByModel_; ///< Model GUID -> .kanim, sorted.
    std::map<Guid, animation::AnimationSet> animations_;  ///< By .kanim.
    std::map<Guid, MotionGraph> graphs_;
    std::map<Guid, Timeline> timelines_;
    NavTiles navTiles_;
};

} // namespace kagami::runtime

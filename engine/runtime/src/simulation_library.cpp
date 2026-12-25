// SPDX-License-Identifier: Apache-2.0
#include "animate.hpp"
#include "physics_sync.hpp"
#include "script_host.hpp"
#include "sequence.hpp"
#include "validation.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/cooked_collision.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/simulation_library.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <optional>
#include <ranges>
#include <utility>

namespace kagami::runtime {
namespace {

/// `error` with the asset it concerns.
[[nodiscard]] std::unexpected<Error> named(const cooked::ManifestEntry& entry, const Error& error) {
    return std::unexpected(Error{.code = error.code,
                                 .message = std::format("{} ({}): {}", toString(entry.guid),
                                                        Manifest::nameOf(entry), error.message)});
}

} // namespace

Result<SimulationLibrary> SimulationLibrary::open(std::filesystem::path directory) {
    auto bytes = platform::readFile(directory / "manifest.bin");
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto manifest = readManifest(*bytes);
    if (!manifest) {
        return std::unexpected(manifest.error());
    }
    SimulationLibrary library;
    library.directory_ = std::move(directory);
    library.manifest_ = std::move(*manifest);
    for (const cooked::ManifestEntry& entry : library.manifest_.entries) {
        if (const auto* clips = library.animationOf(entry); clips != nullptr) {
            library.animationByModel_.emplace_back(entry.guid, clips->guid);
        }
    }
    if (const auto file = platform::readFile(library.directory_ / kNavTilesFile); file) {
        auto tiles = readNavTiles(*file);
        if (tiles) {
            library.navTiles_ = std::move(*tiles);
        } else {
            logWarn("{}; worlds build them again", tiles.error().message);
        }
    }
    return library;
}

const std::vector<std::byte>* SimulationLibrary::findNavTile(const Hash128& key) const noexcept {
    const auto it = navTiles_.find(key);
    return it != navTiles_.end() ? &it->second : nullptr;
}

Hash128 SimulationLibrary::contentHash(const Guid& guid) const noexcept {
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    return entry != nullptr ? Manifest::hashOf(*entry) : Hash128{};
}

Result<const cooked::ManifestEntry*> SimulationLibrary::find(const Guid& guid) const {
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound, "asset not in the manifest: " + toString(guid));
    }
    return entry;
}

Result<const cooked::PhysicsMaterial*> SimulationLibrary::material(const Guid& guid) {
    if (const auto it = materials_.find(guid); it != materials_.end()) {
        return &it->second;
    }
    const auto entry = find(guid);
    if (!entry) {
        return std::unexpected(entry.error());
    }
    const auto material = readArtifact(directory_, **entry, cooked::AssetType::PhysicsMaterial)
                              .and_then([](const std::vector<std::byte>& bytes) {
                                  return readCookedPhysicsMaterial(bytes);
                              });
    if (!material) {
        return named(**entry, material.error());
    }
    return &materials_.emplace(guid, *material).first->second;
}

Result<const physics::Collider*> SimulationLibrary::collider(const Guid& guid) {
    if (const physics::Collider* resident = findCollider(guid); resident != nullptr) {
        return resident;
    }
    const auto entry = find(guid);
    if (!entry) {
        return std::unexpected(entry.error());
    }
    const auto cooked = readArtifact(directory_, **entry, cooked::AssetType::Collider)
                            .and_then([](const std::vector<std::byte>& bytes) {
                                return readCookedCollider(bytes);
                            });
    if (!cooked) {
        return named(**entry, cooked.error());
    }
    std::vector<std::optional<physics::Surface>> slots;
    slots.reserve(cooked->materials.size());
    for (const Guid& name : cooked->materials) {
        if (name.isNull()) {
            slots.emplace_back();
            continue;
        }
        const auto surface = material(name);
        if (!surface) {
            return named(**entry, surface.error());
        }
        slots.emplace_back(physics::Surface{.friction = (*surface)->friction,
                                            .restitution = (*surface)->restitution,
                                            .material = name});
    }
    auto loaded = physics::Collider::load(cooked->stream, slots);
    if (!loaded) {
        return named(**entry, loaded.error());
    }
    return &colliders_.emplace(guid, std::move(*loaded)).first->second;
}

const physics::Collider* SimulationLibrary::findCollider(const Guid& guid) const noexcept {
    const auto it = colliders_.find(guid);
    return it != colliders_.end() ? &it->second : nullptr;
}

Result<const std::string*> SimulationLibrary::script(const Guid& guid) {
    if (const auto it = scripts_.find(guid); it != scripts_.end()) {
        return &it->second;
    }
    const auto entry = find(guid);
    if (!entry) {
        return std::unexpected(entry.error());
    }
    const auto bytes = readArtifact(directory_, **entry, cooked::AssetType::Script);
    if (!bytes) {
        return named(**entry, bytes.error());
    }
    std::string source(bytes->size(), '\0');
    std::ranges::transform(*bytes, source.begin(),
                           [](std::byte b) { return static_cast<char>(b); });
    if (const auto valid = checkScript(source); !valid) {
        return named(**entry, valid.error());
    }
    return &scripts_.emplace(guid, std::move(source)).first->second;
}

const cooked::ManifestEntry*
SimulationLibrary::animationOf(const cooked::ManifestEntry& model) const {
    for (const Guid& guid : manifest_.dependenciesOf(model)) {
        const cooked::ManifestEntry* entry = manifest_.find(guid);
        if (entry != nullptr && entry->type == cooked::AssetType::Animation) {
            return entry;
        }
    }
    return nullptr;
}

const animation::AnimationSet* SimulationLibrary::findAnimation(const Guid& model) const noexcept {
    const auto binding =
        std::ranges::lower_bound(animationByModel_, model, {}, &std::pair<Guid, Guid>::first);
    const auto it = binding != animationByModel_.end() && binding->first == model
                        ? animations_.find(binding->second)
                        : animations_.end();
    return it != animations_.end() ? &it->second : nullptr;
}

Result<const animation::AnimationSet*> SimulationLibrary::animation(const Guid& model) {
    if (const animation::AnimationSet* resident = findAnimation(model); resident != nullptr) {
        return resident;
    }
    const auto entry = find(model);
    if (!entry) {
        return std::unexpected(entry.error());
    }
    const cooked::ManifestEntry* clips = animationOf(**entry);
    if (clips == nullptr) {
        return nullptr;
    }
    auto set = readArtifact(directory_, *clips, cooked::AssetType::Animation)
                   .and_then([](const std::vector<std::byte>& bytes) {
                       return animation::AnimationSet::load(bytes);
                   });
    if (!set) {
        return named(*clips, set.error());
    }
    return &animations_.emplace(clips->guid, std::move(*set)).first->second;
}

const MotionGraph* SimulationLibrary::findMotionGraph(const Guid& guid) const noexcept {
    const auto it = graphs_.find(guid);
    return it != graphs_.end() ? &it->second : nullptr;
}

Result<const MotionGraph*> SimulationLibrary::motionGraph(const Guid& guid) {
    if (const MotionGraph* resident = findMotionGraph(guid); resident != nullptr) {
        return resident;
    }
    const auto entry = find(guid);
    if (!entry) {
        return std::unexpected(entry.error());
    }
    auto graph =
        readArtifact(directory_, **entry, cooked::AssetType::MotionGraph)
            .and_then([](const std::vector<std::byte>& bytes) { return readMotionGraph(bytes); });
    if (!graph) {
        return named(**entry, graph.error());
    }
    return &graphs_.emplace(guid, std::move(*graph)).first->second;
}

const Timeline* SimulationLibrary::findTimeline(const Guid& guid) const noexcept {
    const auto it = timelines_.find(guid);
    return it != timelines_.end() ? &it->second : nullptr;
}

Result<const Timeline*> SimulationLibrary::timeline(const Guid& guid) {
    if (const Timeline* resident = findTimeline(guid); resident != nullptr) {
        return resident;
    }
    const auto entry = find(guid);
    if (!entry) {
        return std::unexpected(entry.error());
    }
    auto timeline =
        readArtifact(directory_, **entry, cooked::AssetType::Sequence)
            .and_then([](const std::vector<std::byte>& bytes) { return readTimeline(bytes); });
    if (!timeline) {
        return named(**entry, timeline.error());
    }
    return &timelines_.emplace(guid, std::move(*timeline)).first->second;
}

Result<const Registry*> SimulationLibrary::prefab(const Guid& guid) {
    if (!prefabs_.contains(guid)) {
        if (auto loaded = loadPrefabs({guid}); !loaded) {
            return std::unexpected(loaded.error());
        }
    }
    return &prefabs_.at(guid);
}

Result<void> SimulationLibrary::preload(const Guid& guid) {
    std::vector<Guid> scenes;
    return find(guid)
        .and_then([&](const cooked::ManifestEntry* entry) { return preload(*entry, scenes); })
        .and_then([&] { return loadPrefabs(std::move(scenes)); });
}

Result<void> SimulationLibrary::loadPrefabs(std::vector<Guid> guids) {
    std::map<Guid, Registry> loaded; // Nothing becomes resident unless everything loads.
    while (!guids.empty()) {
        const Guid guid = guids.back();
        guids.pop_back();
        if (prefabs_.contains(guid) || loaded.contains(guid)) {
            continue; // Scenes may preload each other.
        }
        const auto entry = find(guid);
        if (!entry) {
            return std::unexpected(entry.error());
        }
        auto registry = readPrefab(**entry);
        if (!registry) {
            return named(**entry, registry.error());
        }
        loaded.emplace(guid, std::move(*registry));
        if (auto next = preload(**entry, guids); !next) {
            return next;
        }
    }
    prefabs_.merge(loaded);
    return {};
}

Result<void> SimulationLibrary::preload(const cooked::ManifestEntry& scene,
                                        std::vector<Guid>& scenes) {
    for (const Guid& guid : manifest_.dependenciesOf(scene)) {
        const auto entry = find(guid);
        if (!entry) {
            return named(scene, entry.error());
        }
        if ((*entry)->type == cooked::AssetType::Scene) {
            scenes.push_back(guid);
        } else if ((*entry)->type == cooked::AssetType::Script) {
            if (const auto loaded = script(guid); !loaded) {
                return std::unexpected(loaded.error());
            }
        } else if ((*entry)->type == cooked::AssetType::Sequence) {
            if (const auto loaded = timeline(guid); !loaded) {
                return std::unexpected(loaded.error());
            }
        }
    }
    return {};
}

Result<Registry> SimulationLibrary::readPrefab(const cooked::ManifestEntry& entry) {
    auto registry =
        readArtifact(directory_, entry, cooked::AssetType::Scene)
            .and_then([](const std::vector<std::byte>& bytes) { return readCookedScene(bytes); });
    if (!registry) {
        return registry;
    }
    if (registry->size() == 0) {
        return makeError(ErrorCode::InvalidArgument, "a prefab needs at least one entity");
    }
    if (const auto valid = validateLoaded(*registry); !valid) {
        return std::unexpected(valid.error());
    }
    for (const Entity entity : registry->entities()) {
        if (const auto loaded = loadAssets(*registry, entity); !loaded) {
            return std::unexpected(loaded.error());
        }
        if (auto* transform = registry->get<Transform>(entity); transform != nullptr) {
            *transform = *validated(*transform); // Normalizes the rotation.
        }
    }
    return registry;
}

bool SimulationLibrary::isScene(const Guid& guid) const {
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    return entry != nullptr && entry->type == cooked::AssetType::Scene;
}

Result<void> SimulationLibrary::loadAssets(const Registry& prefab, Entity entity) {
    const auto* body = prefab.get<RigidBody>(entity);
    if ((body != nullptr || prefab.get<Character>(entity) != nullptr) &&
        prefab.get<Transform>(entity) == nullptr) {
        return makeError(ErrorCode::InvalidArgument, "physics entities need a Transform");
    }
    if (body != nullptr) {
        if (auto loaded = loadRigidBody(this, *body); !loaded) {
            return loaded;
        }
    }
    if (auto loaded = loadMotion(this, MotionParts::of(prefab, entity)); !loaded) {
        return loaded;
    }
    if (const auto* sequence = prefab.get<Sequence>(entity); sequence != nullptr) {
        if (auto loaded = loadSequence(this, *sequence); !loaded) {
            return loaded;
        }
    }
    const auto* named = prefab.get<Script>(entity);
    const std::optional<Guid> asset = named != nullptr ? scriptAsset(*named) : std::nullopt;
    if (!asset) {
        return {};
    }
    return script(*asset).transform([](const std::string*) {});
}

std::string_view SimulationLibrary::surfaceName(const Guid& guid) const noexcept {
    const auto it = materials_.find(guid);
    if (it == materials_.end()) {
        return {};
    }
    return textOf(it->second.surface);
}

std::vector<AssetVersion>
SimulationLibrary::versions(const Registry& registry,
                            std::span<const physics::ContactEvent> contacts) const {
    std::vector<Guid> guids;
    for (const physics::ContactEvent& event : contacts) {
        guids.push_back(event.materialA);
        guids.push_back(event.materialB);
    }
    for (const Entity entity : registry.entities()) {
        const auto* body = registry.get<RigidBody>(entity);
        if (body == nullptr) {
            continue;
        }
        for (const Guid& guid : {body->collider, body->material}) {
            if (const cooked::ManifestEntry* entry = manifest_.find(guid); entry != nullptr) {
                guids.push_back(guid);
                const auto dependencies = manifest_.dependenciesOf(*entry);
                guids.insert(guids.end(), dependencies.begin(), dependencies.end());
            }
        }
    }
    const auto resident = [&guids](const auto& assets) {
        std::ranges::copy(std::views::keys(assets), std::back_inserter(guids));
    };
    resident(prefabs_);
    resident(scripts_);
    resident(animations_);
    resident(graphs_);
    resident(timelines_);
    std::ranges::sort(guids);
    guids.erase(std::ranges::unique(guids).begin(), guids.end());
    std::vector<AssetVersion> out;
    out.reserve(guids.size());
    for (const Guid& guid : guids) {
        if (const cooked::ManifestEntry* entry = manifest_.find(guid); entry != nullptr) {
            out.push_back({.guid = guid, .hash = Manifest::hashOf(*entry)});
        }
    }
    return out;
}

Result<void> SimulationLibrary::check(std::span<const AssetVersion> versions) const {
    for (const AssetVersion& version : versions) {
        const auto entry = find(version.guid);
        if (!entry) {
            return std::unexpected(entry.error());
        }
        if (Manifest::hashOf(**entry) != version.hash) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("asset {} ({}) changed since the snapshot",
                                         toString(version.guid), Manifest::nameOf(**entry)));
        }
    }
    return {};
}

} // namespace kagami::runtime

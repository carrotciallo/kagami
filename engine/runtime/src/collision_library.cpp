// SPDX-License-Identifier: Apache-2.0
#include <kagami/platform/system.hpp>
#include <kagami/runtime/collision_library.hpp>
#include <kagami/runtime/cooked_collision.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <optional>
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

Result<CollisionLibrary> CollisionLibrary::open(std::filesystem::path directory) {
    auto bytes = platform::readFile(directory / "manifest.bin");
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto manifest = readManifest(*bytes);
    if (!manifest) {
        return std::unexpected(manifest.error());
    }
    CollisionLibrary library;
    library.directory_ = std::move(directory);
    library.manifest_ = std::move(*manifest);
    return library;
}

Result<const cooked::ManifestEntry*> CollisionLibrary::find(const Guid& guid) const {
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound,
                         "collision asset not in the manifest: " + toString(guid));
    }
    return entry;
}

Result<const cooked::PhysicsMaterial*> CollisionLibrary::material(const Guid& guid) {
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

Result<const physics::Collider*> CollisionLibrary::collider(const Guid& guid) {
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

const physics::Collider* CollisionLibrary::findCollider(const Guid& guid) const noexcept {
    const auto it = colliders_.find(guid);
    return it != colliders_.end() ? &it->second : nullptr;
}

std::string_view CollisionLibrary::surfaceName(const Guid& guid) const noexcept {
    const auto it = materials_.find(guid);
    if (it == materials_.end()) {
        return {};
    }
    const std::array<char, 64>& name = it->second.surface;
    return {name.data(), strnlen(name.data(), name.size())};
}

std::vector<AssetVersion>
CollisionLibrary::versions(const Registry& registry,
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

Result<void> CollisionLibrary::check(std::span<const AssetVersion> versions) const {
    for (const AssetVersion& version : versions) {
        const auto entry = find(version.guid);
        if (!entry) {
            return std::unexpected(entry.error());
        }
        if (Manifest::hashOf(**entry) != version.hash) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("collision asset {} ({}) changed since the snapshot",
                                         toString(version.guid), Manifest::nameOf(**entry)));
        }
    }
    return {};
}

} // namespace kagami::runtime

// SPDX-License-Identifier: Apache-2.0
// What a level needs, and the release of everything else (docs/gameplay.md §5).
#include "asset_unloading.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace kagami::runtime {
namespace {

/// Closes the file that streams `id`, if there is one. Reads in flight still end.
template <typename Id, typename Streamed>
void closeStream(std::unordered_map<Id, Streamed>& streams,
                 std::optional<platform::AsyncReader>& reader, Id id) {
    const auto stream = streams.find(id);
    if (stream == streams.end() || !reader) {
        return;
    }
    const Result<void> closed = reader->close(stream->second.file);
    KAGAMI_ASSERT(closed.has_value(), "a streamed file is open");
    streams.erase(stream);
}

} // namespace

std::vector<Guid> assetsOf(const Registry& registry, Entity entity) {
    std::vector<Guid> out;
    const auto add = [&out](const Guid& guid) {
        if (!guid.isNull()) {
            out.push_back(guid);
        }
    };
    if (const auto* model = registry.get<Model>(entity)) {
        add(model->asset);
    }
    if (const auto* light = registry.get<Light>(entity)) {
        add(light->ies);
        add(light->gobo);
    }
    if (const auto* emitter = registry.get<ParticleEmitter>(entity)) {
        add(emitter->texture);
    }
    if (const auto* source = registry.get<AudioSource>(entity)) {
        add(source->sound);
    }
    if (const auto* motion = registry.get<AnimationGraph>(entity)) {
        add(motion->graph);
    }
    if (const auto* sequence = registry.get<Sequence>(entity)) {
        add(sequence->asset);
    }
    if (const auto* decal = registry.get<Decal>(entity)) {
        add(decal->texture);
        add(decal->normalTexture);
    }
    if (const auto* body = registry.get<RigidBody>(entity)) {
        add(body->collider);
        add(body->material);
    }
    if (const auto* script = registry.get<Script>(entity)) {
        add(parseGuid(textOf(script->name)).value_or(Guid{}));
    }
    return out;
}

void removeMaterials(renderer::Renderer& renderer, const Asset& asset) {
    for (const renderer::MaterialId id : asset.materials) {
        const Result<void> removed = renderer.removeMaterial(id);
        KAGAMI_ASSERT(removed.has_value(), "an asset has its own materials");
    }
}

Result<std::set<Guid>> AssetLibrary::reach(const Guid& scene, const Registry& registry,
                                           std::span<const Entity> keep) const {
    if (manifest_.find(scene) == nullptr) {
        return makeError(ErrorCode::NotFound, "scene not in the manifest: " + toString(scene));
    }
    std::vector<Guid> open{scene};
    for (const Entity entity : keep) {
        const std::vector<Guid> named = assetsOf(registry, entity);
        open.insert(open.end(), named.begin(), named.end());
    }
    std::set<Guid> reached;
    while (!open.empty()) {
        const Guid guid = open.back();
        open.pop_back();
        const cooked::ManifestEntry* entry = manifest_.find(guid);
        if (entry == nullptr || !reached.insert(guid).second) {
            continue; // Not cooked, or seen before.
        }
        const std::span<const Guid> dependencies = manifest_.dependenciesOf(*entry);
        open.insert(open.end(), dependencies.begin(), dependencies.end());
    }
    return reached;
}

void AssetLibrary::unload(renderer::Renderer& renderer, const std::set<Guid>& keep) {
    const auto unused = [&keep](const Asset& asset) {
        const bool cooked = asset.version != Hash128{};
        return cooked && !keep.contains(asset.guid);
    };
    std::unordered_set<renderer::MeshId> drawn;
    for (const Asset& asset : assets_) {
        if (unused(asset)) {
            removeMaterials(renderer, asset);
            continue;
        }
        for (const AssetPart& part : asset.parts) {
            drawn.insert(part.mesh);
        }
    }
    std::erase_if(assets_, unused);
    byGuid_.clear();
    for (std::uint32_t i = 0; i < assets_.size(); ++i) {
        byGuid_.emplace(assets_[i].guid, i);
    }
    std::erase_if(meshes_, [&](const auto& loaded) {
        const renderer::MeshId id = loaded.second.id;
        if (drawn.contains(id)) {
            return false;
        }
        const Result<void> removed = renderer.removeMesh(id);
        KAGAMI_ASSERT(removed.has_value(), "the library has its own meshes");
        closeStream(streamedMeshes_, reader_, id);
        return true;
    });
    std::erase_if(profiles_, [&](const auto& loaded) {
        return !keep.contains(loaded.first) &&
               renderer.removeImage(loaded.second.image).has_value();
    });
    std::erase_if(textures_, [&](const auto& loaded) { return !keep.contains(loaded.first); });
    std::unordered_set<renderer::ImageId> standalone;
    for (const auto& [guid, texture] : textures_) {
        standalone.insert(texture.image);
    }
    std::erase_if(images_, [&](const auto& loaded) {
        const renderer::ImageId id = loaded.second;
        if (standalone.contains(id) || !renderer.removeImage(id)) {
            return false;
        }
        closeStream(streamed_, reader_, id);
        return true;
    });
}

} // namespace kagami::runtime

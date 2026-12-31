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
    if (const auto* overrideMat = registry.get<MaterialOverride>(entity)) {
        add(overrideMat->material);
    }
    if (const auto* light = registry.get<Light>(entity)) {
        add(light->ies);
        add(light->gobo);
    }
    if (const auto* emitter = registry.get<ParticleEmitter>(entity)) {
        add(emitter->texture);
    }
    if (const auto* flurry = registry.get<Flurry>(entity)) {
        add(flurry->asset);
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
    for (const Asset& asset : assets_) {
        if (unused(asset)) {
            removeMaterials(renderer, asset);
        }
    }
    std::erase_if(assets_, unused);
    byGuid_.clear();
    for (std::uint32_t i = 0; i < assets_.size(); ++i) {
        byGuid_.emplace(assets_[i].guid, i);
    }
    std::erase_if(profiles_, [&](const auto& loaded) {
        return !keep.contains(loaded.first) &&
               renderer.removeImage(loaded.second.image).has_value();
    });
    std::erase_if(environments_, [&](const auto& loaded) {
        return !keep.contains(loaded.first) &&
               renderer.removeImage(loaded.second.table).has_value();
    });
    std::erase_if(textures_, [&](const auto& loaded) { return !keep.contains(loaded.first); });
    std::erase_if(materials_, [&](const auto& loaded) {
        if (keep.contains(loaded.first)) {
            return false;
        }
        const Result<void> removed = renderer.removeMaterial(loaded.second.id);
        KAGAMI_ASSERT(removed.has_value(), "the library has its own materials");
        return true;
    });
    releaseUnused(renderer);
}

void AssetLibrary::releaseUnused(renderer::Renderer& renderer) {
    std::unordered_set<renderer::MeshId> drawn;
    for (const Asset& asset : assets_) {
        for (const AssetPart& part : asset.parts) {
            drawn.insert(part.mesh);
        }
    }
    std::erase_if(meshes_, [&](const auto& loaded) {
        const renderer::MeshId id = loaded.second.id;
        if (drawn.contains(id)) {
            return false;
        }
        const Result<void> removed = renderer.removeMesh(id);
        KAGAMI_ASSERT(removed.has_value(), "the library has its own meshes");
        streamedMeshes_.erase(id);
        return true;
    });
    std::unordered_set<renderer::ImageId> standalone;
    for (const auto& [guid, texture] : textures_) {
        standalone.insert(texture.image);
    }
    std::erase_if(images_, [&](const auto& loaded) {
        const renderer::ImageId id = loaded.second;
        if (standalone.contains(id) || !renderer.removeImage(id)) {
            return false;
        }
        streamed_.erase(id);
        return true;
    });
    std::set<Hash128> activeNeural;
    for (const Asset& asset : assets_) {
        activeNeural.insert(asset.neuralSets.begin(), asset.neuralSets.end());
    }
    for (const auto& [guid, mat] : materials_) {
        if (mat.neuralSet != Hash128{}) {
            activeNeural.insert(mat.neuralSet);
        }
    }
    std::erase_if(neuralSets_, [&](const auto& loaded) {
        if (activeNeural.contains(loaded.first)) {
            return false;
        }
        for (const renderer::ImageId id : loaded.second) {
            const Result<void> removed = renderer.removeImage(id);
            KAGAMI_ASSERT(removed.has_value(), "unused neural texture set image still sampled");
        }
        return true;
    });
}

} // namespace kagami::runtime

// SPDX-License-Identifier: Apache-2.0
#include "sound_bank.hpp"

#include <kagami/core/log.hpp>

#include <utility>

namespace kagami::runtime {
namespace {

[[nodiscard]] SoundBank::Content read(const AssetLibrary& assets, const Guid& guid,
                                      cooked::AssetType type) {
    const auto content = [](auto&& loaded) -> SoundBank::Content {
        if (!loaded) {
            logError("audio: {}", loaded.error().message);
            return {};
        }
        return *std::forward<decltype(loaded)>(loaded);
    };
    if (type == cooked::AssetType::SoundCue) {
        return content(assets.loadSoundCue(guid));
    }
    if (type == cooked::AssetType::Music) {
        return content(assets.loadMusic(guid));
    }
    return content(assets.loadSound(guid)); // Fails for every other type.
}

} // namespace

const SoundBank::Content& SoundBank::get(const AssetLibrary& assets, const Guid& guid) {
    const cooked::ManifestEntry* entry = assets.manifest().find(guid);
    const Hash128 hash = entry != nullptr ? Manifest::hashOf(*entry) : Hash128{};
    const auto [found, added] = loaded_.try_emplace(guid);
    if (added || found->second.hash != hash) {
        found->second = {
            .hash = hash,
            .content =
                read(assets, guid, entry != nullptr ? entry->type : cooked::AssetType::Sound)};
    }
    return found->second.content;
}

SoundBank::Sound SoundBank::sound(const AssetLibrary& assets, const Guid& guid) {
    const auto* sound = std::get_if<Sound>(&get(assets, guid));
    return sound != nullptr ? *sound : nullptr;
}

void SoundBank::retain(const std::set<Guid>& keep) {
    std::erase_if(loaded_, [&keep](const auto& loaded) { return !keep.contains(loaded.first); });
}

} // namespace kagami::runtime

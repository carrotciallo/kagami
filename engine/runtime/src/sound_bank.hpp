// SPDX-License-Identifier: Apache-2.0
#pragma once

// What the audio player has read (docs/audio.md §6, docs/gameplay.md §8).

#include <kagami/audio/sound.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/sound_assets.hpp>

#include <map>
#include <memory>
#include <set>
#include <variant>

namespace kagami::runtime {

/// Reads every asset once, and again when its artifact changed.
class SoundBank {
public:
    using Sound = std::shared_ptr<const audio::Sound>;
    /// Nothing when the asset cannot be read; the log says why.
    using Content = std::variant<std::monostate, Sound, SoundCue, MusicPiece>;

    /// Valid until the next call for the same GUID.
    [[nodiscard]] const Content& get(const AssetLibrary& assets, const Guid& guid);
    /// Null when `guid` is not a sound.
    [[nodiscard]] Sound sound(const AssetLibrary& assets, const Guid& guid);

    /// Forgets the others. What plays holds on to its sound.
    void retain(const std::set<Guid>& keep);

private:
    struct Loaded {
        Hash128 hash; ///< Of the artifact.
        Content content;
    };
    std::map<Guid, Loaded> loaded_;
};

} // namespace kagami::runtime

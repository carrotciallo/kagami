// SPDX-License-Identifier: Apache-2.0
#pragma once

// Sources of sound cues (`.sound.json`) and music (`.music.json`): docs/gameplay.md §8.

#include "json_members.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/runtime/sound_assets.hpp>

#include <vector>

namespace kagami::cooker {

[[nodiscard]] Result<runtime::SoundCue> parseCue(const yyjson_val* json);
[[nodiscard]] Result<runtime::MusicPiece> parseMusicPiece(const yyjson_val* json);
/// The sounds they play, sorted, each once.
[[nodiscard]] std::vector<Guid> dependenciesOf(const runtime::SoundCue& cue);
[[nodiscard]] std::vector<Guid> dependenciesOf(const runtime::MusicPiece& piece);

/// The member "bus", Effects by default.
[[nodiscard]] runtime::AudioBus busOf(Members& m);

} // namespace kagami::cooker

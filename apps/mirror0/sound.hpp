// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/error.hpp>
#include <kagami/platform/audio_output.hpp>
#include <kagami/runtime/audio_player.hpp>

#include <memory>

namespace kagami::mirror0 {

/// The sounds of the world on the default device.
struct Sound {
    explicit Sound(runtime::AudioPlayer loaded);

    runtime::AudioPlayer player;
    platform::AudioOutput output; ///< Renders `player`: destroyed first.
};

/// Reads the default HRTF.
[[nodiscard]] Result<std::unique_ptr<Sound>> openSound();

} // namespace kagami::mirror0

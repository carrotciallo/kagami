// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/audio/sound.hpp>
#include <kagami/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <span>

namespace kagami::cooker {

enum class SoundFormat : std::uint8_t {
    Auto, ///< Opus for sounds of more than 10 s.
    Pcm,
    Opus,
};

/// Reads a WAV file of one or two channels and resamples it to audio::kSampleRate.
[[nodiscard]] Result<audio::Sound> cookAudio(std::span<const std::byte> wav, SoundFormat format);

} // namespace kagami::cooker

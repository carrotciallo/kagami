// SPDX-License-Identifier: Apache-2.0
#pragma once

// Sounds and their cooked form, .kaudio (docs/audio.md §6).

#include <kagami/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <variant>
#include <vector>

namespace kagami::audio {

inline constexpr std::uint32_t kSampleRate = 48000;
/// Of every Opus packet: 20 ms.
inline constexpr std::uint32_t kOpusPacketFrames = 960;

/// Interleaved samples.
using PcmSamples = std::vector<std::int16_t>;

struct OpusPackets {
    /// Frames that the encoder put in front of the sound.
    std::uint32_t preSkip = 0;
    std::vector<std::uint32_t> ends; ///< Of each packet in `bytes`.
    std::vector<std::byte> bytes;
};

/// At kSampleRate. Every sound given to a mixer holds what validate() asks for.
struct Sound {
    std::uint32_t channels = 1;
    std::uint64_t frames = 0;
    std::variant<PcmSamples, OpusPackets> data;
};

/// One or two channels, at least one frame, and data for all of them.
[[nodiscard]] Result<void> validate(const Sound& sound);

/// The bytes of a .kaudio.
[[nodiscard]] std::vector<std::byte> writeSound(const Sound& sound);
/// Reads and validates them.
[[nodiscard]] Result<Sound> readSound(std::span<const std::byte> bytes);

} // namespace kagami::audio

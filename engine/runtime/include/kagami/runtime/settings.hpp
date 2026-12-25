// SPDX-License-Identifier: Apache-2.0
#pragma once

// What a player sets and a game keeps between runs (docs/shipping.md §3). No part of the world:
// neither hashes nor replays know it.

#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/actions.hpp>
#include <kagami/runtime/audio_player.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace kagami::runtime {

struct Settings {
    bool fullscreen = true;
    std::array<std::uint32_t, 2> windowSize{1280, 720}; ///< Without fullscreen; logical pixels.
    bool hdr = true;                                    ///< If the display has it.
    float paperWhiteNits = 203.0F;                      ///< In [80, 500].
    bool vsync = true;
    bool frameGeneration = false; ///< Where the GPU and the build have it.

    renderer::QualityTier quality = renderer::QualityTier::High;
    float renderScale = 0.0F; ///< In [0.5, 1], or 0: what holds `frameRate`.
    float frameRate = 60.0F;  ///< In [30, 240].
    renderer::Upscaler upscaler = renderer::Upscaler::Taau;

    Volumes volumes; ///< In [0, 1].

    std::string locale;                                ///< BCP 47; empty: that of the system.
    std::map<std::string, double, std::less<>> values; ///< Of the game itself.

    BindingOverrides bindings;

    friend bool operator==(const Settings&, const Settings&) = default;
};

/// How frames reach their size with these fields of `Settings`.
[[nodiscard]] renderer::Upscaling upscalingOf(float renderScale, float frameRate,
                                              renderer::Upscaler upscaler) noexcept;

[[nodiscard]] std::string settingsJson(const Settings& settings);
/// A field that is missing or wrong keeps its default, with a warning in the log if it is wrong.
/// Unknown fields are dropped. Fails for text that is no JSON object and for a newer version.
[[nodiscard]] Result<Settings> parseSettings(std::string_view text);

/// The defaults without a file. A file that cannot be used is renamed to `<name>.bad.json`, with a
/// warning, and the game starts with the defaults.
[[nodiscard]] Settings loadSettings(const std::filesystem::path& path);
[[nodiscard]] Result<void> saveSettings(const std::filesystem::path& path,
                                        const Settings& settings);

} // namespace kagami::runtime

// SPDX-License-Identifier: Apache-2.0
#pragma once

// Packages of a game (docs/shipping.md §7): a program next to the assets that it can reach.

#include <kagami/core/error.hpp>
#include <kagami/runtime/manifest.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::exporter {

/// One input action declared in a `*.game.json` file.
struct ActionSpec {
    std::string name;
    std::string kind = "button"; ///< "button", "axis", or "stick".
    std::vector<std::string> bindings;

    friend bool operator==(const ActionSpec&, const ActionSpec&) = default;
};

/// A `*.game.json` file.
struct GameDescription {
    std::string id; ///< Reverse DNS (platform::userDirectories()).
    std::string title;
    std::string program; ///< Name of the executable, without .exe.
    std::string version;
    std::vector<std::string> roots; ///< Assets by name: these and all that they depend on ship.
    std::string start;              ///< Start scene asset name (optional).
    std::string fonts;              ///< Font set asset name (optional).
    std::string hud;                ///< HUD UI document asset name (optional).
    std::string menu;               ///< Menu UI document asset name (optional).
    std::string executable;         ///< Optional custom C++ game binary path (RFC 0006 §3.6).
    float bloom = 0.04F;
    float vignette = 0.2F;
    /// Rows of the frame that are lit (docs/shipping.md §7); 0 lights every pixel.
    std::uint32_t lightingRows = 0;
    std::vector<ActionSpec> actions;

    friend bool operator==(const GameDescription&, const GameDescription&) = default;
};
[[nodiscard]] Result<GameDescription> parseGame(std::string_view json);
[[nodiscard]] std::string writeGameJson(const GameDescription& game);

/// `manifest` with only what `roots` reach.
[[nodiscard]] Result<runtime::Manifest> reachable(const runtime::Manifest& manifest,
                                                  std::span<const std::string> roots);

/// The highest `<prefix>X.Y.Z` in `program`, as in "2.38" for the prefix "GLIBC_". Empty without
/// one.
[[nodiscard]] std::string newestVersion(std::span<const std::byte> program,
                                        std::string_view prefix);

enum class Platform : std::uint8_t { Linux, Windows };

struct PackageInputs {
    GameDescription game;
    Platform platform{};
    std::filesystem::path program;
    std::filesystem::path assets;  ///< Output of kagami_cook.
    std::filesystem::path shaders; ///< Every .spv file in it ships.
    std::filesystem::path hrtf;
    std::filesystem::path license;       ///< Text of the license of the game, if there is one.
    std::filesystem::path engineLicense; ///< Of the engine, if `license` is another one.
    std::filesystem::path notices;       ///< THIRD_PARTY_NOTICES.txt of the program.
    std::vector<std::filesystem::path> assetLicenses; ///< Each as assets/licenses.json.
    /// Where assets without an entry in them are works of the authors of the game; or empty.
    std::filesystem::path ownAssets;
    /// Every file below it ships at the same place: vendor runtimes next to the program, and the
    /// texts of their licenses. Empty without any.
    std::filesystem::path vendor;
};

/// Writes the package to `directory`, which is missing or empty. The same inputs give the same
/// files.
[[nodiscard]] Result<void> writePackage(const PackageInputs& inputs,
                                        const std::filesystem::path& directory);

} // namespace kagami::exporter

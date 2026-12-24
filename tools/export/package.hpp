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

/// A `*.game.json` file.
struct GameDescription {
    std::string id; ///< Reverse DNS (platform::userDirectories()).
    std::string title;
    std::string program; ///< Name of the executable, without .exe.
    std::string version;
    std::vector<std::string> roots; ///< Assets by name: these and all that they depend on ship.
};
[[nodiscard]] Result<GameDescription> parseGame(std::string_view json);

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
    std::filesystem::path license;       ///< Text of the license of the game.
    std::filesystem::path notices;       ///< THIRD_PARTY_NOTICES.txt of the program.
    std::filesystem::path assetLicenses; ///< assets/licenses.json.
    /// Every file below it ships at the same place: vendor runtimes next to the program, and the
    /// texts of their licenses. Empty without any.
    std::filesystem::path vendor;
};

/// Writes the package to `directory`, which is missing or empty. The same inputs give the same
/// files.
[[nodiscard]] Result<void> writePackage(const PackageInputs& inputs,
                                        const std::filesystem::path& directory);

} // namespace kagami::exporter

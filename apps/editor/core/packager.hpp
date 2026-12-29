// SPDX-License-Identifier: Apache-2.0
#pragma once

// Packages of a project that needs no program of its own (docs/shipping.md §7): the player that the
// ship preset has built, with what the project cooks.

#include "asset_browser.hpp"
#include "package.hpp"
#include "project.hpp"

#include <kagami/core/error.hpp>

#include <filesystem>
#include <span>
#include <vector>

namespace kagami::editor {

/// What the target kagami_player_kit writes for one platform.
struct PlayerKit {
    exporter::Platform platform{};
    std::filesystem::path directory;
};
/// Those in `linux` and `windows` below the directories; the first one of each platform.
[[nodiscard]] std::vector<PlayerKit> findPlayers(std::span<const std::filesystem::path> below);

struct PackageRequest {
    ProjectInfo project;
    std::filesystem::path cooked;
    /// The sources that failed to cook. `cooked` has the last good version of their assets, which
    /// does not ship.
    std::vector<SourceAsset> broken;
    std::filesystem::path hrtf;
    /// Of the assets that come with the engine; a licenses.json of the project comes before it.
    std::filesystem::path engineLicenses;
    std::filesystem::path out; ///< Gets a directory for the package.
};
struct Package {
    std::filesystem::path directory;
    bool credited = false; ///< Else the project has no licenses.json, and all in it is its own.
};
/// Writes `<out>/<program>-<version>-<platform>-x86_64`. Takes the place of an older package of the
/// same game, and of nothing else.
[[nodiscard]] Result<Package> writePackage(const PackageRequest& request, const PlayerKit& player);

} // namespace kagami::editor

// SPDX-License-Identifier: Apache-2.0
#include "packager.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/manifest.hpp>

#include <cooker.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace kagami::editor {
namespace {

using exporter::Platform;

struct Target {
    Platform platform;
    std::string_view name;
    std::string_view program;
};
constexpr std::array kTargets{Target{Platform::Linux, "linux", "kagami_player"},
                              Target{Platform::Windows, "windows", "kagami_player.exe"}};

[[nodiscard]] const Target& targetOf(Platform platform) {
    return *std::ranges::find(kTargets, platform, &Target::platform);
}

[[nodiscard]] Result<exporter::GameDescription> readDescription(const std::filesystem::path& file) {
    return platform::readFile(file).and_then([](const std::vector<std::byte>& bytes) {
        std::string text(bytes.size(), '\0');
        std::ranges::transform(bytes, text.begin(),
                               [](std::byte b) { return std::to_integer<char>(b); });
        return exporter::parseGame(text);
    });
}

/// The file if it is there, or an empty path.
[[nodiscard]] std::filesystem::path ifThere(std::filesystem::path file) {
    std::error_code error;
    return std::filesystem::exists(file, error) ? std::move(file) : std::filesystem::path{};
}

/// Fails if the package has an asset whose source did not cook: it would be an older version.
[[nodiscard]] Result<void> checkAssets(const PackageRequest& request,
                                       const std::filesystem::path& package) {
    if (request.broken.empty()) {
        return {};
    }
    const auto files = cooker::sourceFiles(request.cooked);
    if (!files) {
        return std::unexpected(files.error());
    }
    const auto manifest = platform::readFile(package / "data" / "assets" / "manifest.bin")
                              .and_then([](const std::vector<std::byte>& bytes) {
                                  return runtime::readManifest(bytes);
                              });
    if (!manifest) {
        return std::unexpected(manifest.error());
    }
    for (const SourceAsset& broken : request.broken) {
        const bool ships =
            broken.guid.isNull() || // Nobody knows what it would be.
            std::ranges::any_of(
                manifest->entries, [&](const runtime::cooked::ManifestEntry& entry) {
                    const auto file = files->find(entry.guid);
                    return entry.guid == broken.guid ||
                           (file != files->end() && file->second.lexically_normal() ==
                                                        broken.sourcePath.lexically_normal());
                });
        if (ships) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}: {}", broken.relativePath, broken.error));
        }
    }
    return {};
}

/// Moves a package that is complete to its place. The one before stays until that is done.
[[nodiscard]] Result<void> replacePackage(const std::filesystem::path& from,
                                          const std::filesystem::path& to, std::string_view game) {
    std::error_code error;
    const auto failed = [&] {
        return makeError(ErrorCode::Io,
                         std::format("cannot write {}: {}", to.string(), error.message()));
    };
    std::filesystem::path backup = to;
    backup += ".old";
    if (std::filesystem::exists(backup, error) && !std::filesystem::exists(to, error)) {
        std::filesystem::rename(backup, to, error); // The editor ended between the two steps below.
        if (error) {
            return failed();
        }
    }
    if (std::filesystem::exists(to, error)) {
        const auto old = readDescription(to / "data" / "game.json");
        if (!old || old->id != game) {
            return makeError(
                ErrorCode::InvalidArgument,
                std::format("{} is there, and is no package of this game", to.string()));
        }
        std::filesystem::remove_all(backup, error);
        if (!error) {
            std::filesystem::rename(to, backup, error);
        }
        if (error) {
            return failed();
        }
    }
    std::filesystem::rename(from, to, error);
    if (error) {
        auto result = failed();
        std::filesystem::rename(backup, to, error);
        return result;
    }
    std::filesystem::remove_all(backup, error); // Else the next package does it.
    return {};
}

} // namespace

std::vector<PlayerKit> findPlayers(std::span<const std::filesystem::path> below) {
    std::vector<PlayerKit> kits;
    for (const Target& target : kTargets) {
        for (const std::filesystem::path& directory : below) {
            if (!ifThere(directory / target.name / target.program).empty()) {
                kits.push_back({.platform = target.platform, .directory = directory / target.name});
                break;
            }
        }
    }
    return kits;
}

Result<Package> writePackage(const PackageRequest& request, const PlayerKit& player) {
    const ProjectInfo& project = request.project;
    if (project.gameFile.empty()) {
        return makeError(ErrorCode::InvalidArgument, "the project has no *.game.json");
    }
    auto game = readDescription(project.gameFile);
    if (!game) {
        return std::unexpected(game.error());
    }
    if (!game->executable.empty()) {
        return makeError(ErrorCode::Unsupported,
                         "the game has a program of its own, which kagami_package_game() packages "
                         "(docs/shipping.md §7)");
    }
    const Target& target = targetOf(player.platform);
    const std::filesystem::path directory =
        request.out / std::format("{}-{}-{}-x86_64", game->program, game->version, target.name);
    const std::string id = game->id;
    const std::filesystem::path licenses = ifThere(project.root / "licenses.json");
    exporter::PackageInputs inputs{.game = std::move(*game),
                                   .platform = player.platform,
                                   .program = player.directory / target.program,
                                   .assets = request.cooked,
                                   .shaders = player.directory / "shaders",
                                   .hrtf = request.hrtf,
                                   .license = ifThere(project.root / "LICENSE"),
                                   .engineLicense = player.directory / "LICENSE",
                                   .notices = player.directory / "THIRD_PARTY_NOTICES.txt",
                                   .assetLicenses = {request.engineLicenses},
                                   .ownAssets =
                                       licenses.empty() ? project.root : std::filesystem::path{},
                                   .vendor = ifThere(player.directory / "vendor")};
    if (!licenses.empty()) {
        inputs.assetLicenses.insert(inputs.assetLicenses.begin(), licenses);
    }
    // One that fails leaves the old package alone.
    std::filesystem::path partial = directory;
    partial += ".partial";
    std::error_code error;
    std::filesystem::remove_all(partial, error);
    return exporter::writePackage(inputs, partial)
        .and_then([&] { return checkAssets(request, partial); })
        .and_then([&] { return replacePackage(partial, directory, id); })
        .transform([&] { return Package{.directory = directory, .credited = !licenses.empty()}; })
        .transform_error([&](Error failed) {
            std::filesystem::remove_all(partial, error);
            return failed;
        });
}

} // namespace kagami::editor

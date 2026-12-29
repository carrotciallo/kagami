// SPDX-License-Identifier: Apache-2.0
#pragma once

// Project creation, opening and recent-projects persistence (RFC 0006 §4 ED2, ED7).

#include "asset_browser.hpp"

#include <kagami/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

enum class ProjectTemplate : std::uint8_t { Empty, LitRoom, DioramaStarter };

struct ProjectInfo {
    std::filesystem::path root;
    std::filesystem::path gameFile; ///< Empty for a directory of assets without a game.
    std::string id;
    std::string title;
    std::string startScene;
};

/// Creates a new project in `dir` with a `.game.json`, starter `main.scene.json` and its
/// `.meta.json` sidecar. Fails if `title` is empty or a `.game.json` already exists in `dir`.
[[nodiscard]] Result<ProjectInfo> createProject(const std::filesystem::path& dir,
                                                std::string_view title, ProjectTemplate tpl);

/// Adds a scene to the project at `root`.
[[nodiscard]] Result<SourceAsset> createScene(const std::filesystem::path& root,
                                              std::string_view name, ProjectTemplate tpl);

/// Opens a project from either its directory or a specific `*.game.json` file. A directory without
/// one is a project that cannot be played or packaged.
[[nodiscard]] Result<ProjectInfo> openProject(const std::filesystem::path& dirOrGameFile);

/// Persisted list of recently opened projects stored in the user's config directory.
class RecentProjects {
public:
    static constexpr std::size_t kMaxEntries = 12;

    /// Loads the recent-projects list. When `configRoot` is non-empty, stores beneath it instead
    /// of the OS user config directory (for tests).
    [[nodiscard]] static Result<RecentProjects> open(const std::filesystem::path& configRoot = {});

    /// Moves `projectPath` to the front of the list (deduplicated, capped at `kMaxEntries`).
    void add(const std::filesystem::path& projectPath);
    /// Removes `projectPath` from the list if present.
    void remove(const std::filesystem::path& projectPath);

    [[nodiscard]] const std::vector<std::filesystem::path>& entries() const noexcept {
        return entries_;
    }

    [[nodiscard]] Result<void> save() const;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    RecentProjects(std::filesystem::path path, std::vector<std::filesystem::path> entries)
        : path_(std::move(path)), entries_(std::move(entries)) {}

    std::filesystem::path path_;
    std::vector<std::filesystem::path> entries_;
};

} // namespace kagami::editor

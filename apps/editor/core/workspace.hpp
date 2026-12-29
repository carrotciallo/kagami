// SPDX-License-Identifier: Apache-2.0
#pragma once

// The project that the editor has open: its sources, and their cooked output, which follows them
// in the background (RFC 0006 §3.5).

#include "asset_browser.hpp"
#include "cook_service.hpp"
#include "project.hpp"

#include <kagami/platform/file_watcher.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace kagami::editor {

class Workspace {
public:
    struct Desc {
        ProjectInfo info;
        std::filesystem::path cooked; ///< Outside of the project, whose changes start a cook.
        std::vector<std::filesystem::path> searchPaths;
        JobSystem* jobs = nullptr;
    };
    /// Starts to cook.
    [[nodiscard]] static Result<std::unique_ptr<Workspace>> open(Desc desc);

    [[nodiscard]] const ProjectInfo& info() const { return info_; }
    [[nodiscard]] const std::filesystem::path& cooked() const { return cooked_; }
    [[nodiscard]] std::span<const std::filesystem::path> searchPaths() const {
        return searchPaths_;
    }
    /// Whether there is any cooked output yet.
    [[nodiscard]] bool hasOutput() const;
    /// Whether poll() has another cook to come.
    [[nodiscard]] bool cooking() const { return cook_.busy(); }
    /// Why the last cook made nothing at all, if so.
    [[nodiscard]] const std::optional<Error>& problem() const { return problem_; }

    /// By their paths, as of the last cook, with its errors.
    [[nodiscard]] std::span<const SourceAsset> sources() const { return sources_; }
    /// Null for a GUID that no source has.
    [[nodiscard]] const SourceAsset* find(const Guid& guid) const;
    /// Reads the source of a scene as it is when it is called. Outlives the workspace.
    [[nodiscard]] runtime::PrefabResolver prefabs() const;

    /// Cooks once the changes of the sources have settled. Returns a cook that has finished; its
    /// sources are in sources() already.
    [[nodiscard]] std::optional<CookSummary> poll(std::uint64_t now);
    /// Takes files into account that were just written, without a wait.
    void refresh();

private:
    using Files = std::map<Guid, std::filesystem::path>;

    Workspace(Desc desc, platform::FileWatcher watcher);
    void setSources(std::vector<SourceAsset> sources);

    ProjectInfo info_;
    std::filesystem::path cooked_;
    std::vector<std::filesystem::path> searchPaths_;
    std::vector<SourceAsset> sources_;
    std::shared_ptr<Files> files_ = std::make_shared<Files>(); ///< Of prefabs().
    platform::FileWatcher watcher_;
    std::optional<std::uint64_t> changed_; ///< When, while a cook waits for more.
    std::optional<Error> problem_;
    CookService cook_;
};

} // namespace kagami::editor

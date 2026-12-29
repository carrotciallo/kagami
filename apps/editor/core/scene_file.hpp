// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "scene_document.hpp"

#include <kagami/core/error.hpp>

#include <filesystem>
#include <string>
#include <utility>

namespace kagami::editor {

/// A scene document and the source file that it came from.
class SceneFile {
public:
    /// `prefabs` finds the scenes of its prefab instances.
    [[nodiscard]] static Result<SceneFile> open(const std::filesystem::path& path,
                                                runtime::PrefabResolver prefabs);

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }
    [[nodiscard]] SceneDocument& document() { return document_; }
    [[nodiscard]] const SceneDocument& document() const { return document_; }
    /// Whether the file is no longer as it was read or saved: a save would undo the work of
    /// another program.
    [[nodiscard]] bool changedOutside() const;
    /// Goes on with a text that was never saved. The world has to be made anew.
    [[nodiscard]] Result<void> restore(std::string text);
    /// Puts the text of the document in place of the file.
    [[nodiscard]] Result<void> save();

private:
    SceneFile(std::filesystem::path path, std::string onDisk, SceneDocument document,
              runtime::PrefabResolver prefabs)
        : path_(std::move(path)), onDisk_(std::move(onDisk)), document_(std::move(document)),
          prefabs_(std::move(prefabs)) {}

    std::filesystem::path path_;
    std::string onDisk_;
    SceneDocument document_;
    runtime::PrefabResolver prefabs_;
};

} // namespace kagami::editor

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
    [[nodiscard]] static Result<SceneFile> open(const std::filesystem::path& path);

    [[nodiscard]] SceneDocument& document() { return document_; }
    [[nodiscard]] const SceneDocument& document() const { return document_; }
    /// Whether the file is no longer as it was read or saved: a save would undo the work of
    /// another program.
    [[nodiscard]] bool changedOutside() const;
    /// Puts the text of the document in place of the file.
    [[nodiscard]] Result<void> save();

private:
    SceneFile(std::filesystem::path path, std::string onDisk, SceneDocument document)
        : path_(std::move(path)), onDisk_(std::move(onDisk)), document_(std::move(document)) {}

    std::filesystem::path path_;
    std::string onDisk_;
    SceneDocument document_;
};

} // namespace kagami::editor

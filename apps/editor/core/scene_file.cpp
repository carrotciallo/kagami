// SPDX-License-Identifier: Apache-2.0
#include "scene_file.hpp"

#include "json_text.hpp"

#include <kagami/platform/system.hpp>

#include <span>
#include <system_error>
#include <vector>

namespace kagami::editor {

Result<SceneFile> SceneFile::open(const std::filesystem::path& path,
                                  runtime::PrefabResolver prefabs) {
    // The save replaces the file, and not a link to it.
    std::error_code error;
    std::filesystem::path real = std::filesystem::canonical(path, error);
    if (error) {
        return makeError(ErrorCode::NotFound, "no such file: " + path.string());
    }
    auto text = readText(real);
    if (!text) {
        return std::unexpected(text.error());
    }
    auto document = SceneDocument::open(*text, prefabs);
    if (!document) {
        return makeError(document.error().code, real.string() + ": " + document.error().message);
    }
    return SceneFile(std::move(real), std::move(*text), std::move(*document), std::move(prefabs));
}

bool SceneFile::changedOutside() const {
    return readText(path_) != onDisk_;
}

Result<void> SceneFile::restore(std::string text) {
    return SceneDocument::open(std::move(text), prefabs_).transform([&](SceneDocument document) {
        document_ = std::move(document);
        document_.setUnsaved();
    });
}

Result<void> SceneFile::save() {
    std::string text = document_.text();
    return platform::writeFileAtomic(path_, std::as_bytes(std::span(text)),
                                     platform::Durability::Disk)
        .transform([&] {
            onDisk_ = std::move(text);
            document_.setSaved();
        });
}

} // namespace kagami::editor

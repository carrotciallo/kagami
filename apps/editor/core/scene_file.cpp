// SPDX-License-Identifier: Apache-2.0
#include "scene_file.hpp"

#include <kagami/platform/system.hpp>

#include <algorithm>
#include <cstddef>
#include <span>
#include <system_error>
#include <vector>

namespace kagami::editor {
namespace {

[[nodiscard]] Result<std::string> readText(const std::filesystem::path& path) {
    return platform::readFile(path).transform([](const std::vector<std::byte>& bytes) {
        std::string text(bytes.size(), '\0');
        std::ranges::transform(bytes, text.begin(),
                               [](std::byte b) { return std::to_integer<char>(b); });
        return text;
    });
}

} // namespace

Result<SceneFile> SceneFile::open(const std::filesystem::path& path) {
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
    auto document = SceneDocument::open(*text);
    if (!document) {
        return makeError(document.error().code, real.string() + ": " + document.error().message);
    }
    return SceneFile(std::move(real), std::move(*text), std::move(*document));
}

bool SceneFile::changedOutside() const {
    return readText(path_) != onDisk_;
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

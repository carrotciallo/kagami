// SPDX-License-Identifier: Apache-2.0
#include "source_document.hpp"

#include "json_text.hpp"

#include <kagami/platform/system.hpp>

#include <algorithm>
#include <span>
#include <utility>

namespace kagami::editor {

Result<SourceDocument> SourceDocument::open(DocumentSource source) {
    const std::string path = source.path.string();
    const DocType* type = source.meta ? &metaType(source.kind) : documentType(source.kind);
    if (type == nullptr) {
        return makeError(ErrorCode::Unsupported, "the editor has no form for " + path);
    }
    // The save replaces the file, and not a link to it.
    std::error_code error;
    source.path = std::filesystem::canonical(source.path, error);
    if (error) {
        return makeError(ErrorCode::NotFound, "no such file: " + path);
    }
    return readText(source.path)
        .and_then([&](std::string text) {
            return JsonDocument::open(std::move(text),
                                      source.meta ? metaCheck() : documentCheck(source.kind));
        })
        .transform([&](JsonDocument document) {
            return SourceDocument(std::move(source), *type, std::move(document));
        })
        .transform_error([&](const Error& cause) {
            return Error{.code = cause.code, .message = path + ": " + cause.message};
        });
}

bool SourceDocument::changedOutside() const {
    return readText(source_.path) != document_.savedText();
}

Result<void> SourceDocument::save() {
    if (!document_.problem().empty()) {
        return makeError(ErrorCode::InvalidArgument, document_.problem());
    }
    return platform::writeFileAtomic(source_.path, std::as_bytes(std::span(document_.text())),
                                     platform::Durability::Disk)
        .transform([&] { document_.setSaved(); });
}

bool OpenDocuments::modified() const {
    return std::ranges::any_of(
        all, [](const SourceDocument& open) { return open.document().modified(); });
}

} // namespace kagami::editor

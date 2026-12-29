// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "doc_schema.hpp"
#include "json_document.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>

#include <cstddef>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace kagami::editor {

/// Which file to open.
struct DocumentSource {
    std::filesystem::path path;
    std::string kind; ///< Of the source, also for its meta.
    bool meta = false;
    Guid asset; ///< Null for the file of the game.
};

/// A JSON source, or the meta beside a source of any kind, while the user edits it.
class SourceDocument {
public:
    /// Fails if the editor knows no documents of this kind.
    [[nodiscard]] static Result<SourceDocument> open(DocumentSource source);

    [[nodiscard]] const DocumentSource& source() const { return source_; }
    [[nodiscard]] const std::filesystem::path& path() const { return source_.path; }
    [[nodiscard]] const std::string& kind() const { return source_.kind; }
    [[nodiscard]] bool isMeta() const { return source_.meta; }
    [[nodiscard]] const Guid& asset() const { return source_.asset; }
    [[nodiscard]] const DocType& type() const { return *type_; }
    [[nodiscard]] JsonDocument& document() { return document_; }
    [[nodiscard]] const JsonDocument& document() const { return document_; }
    /// Whether another program wrote the file since it was read or saved.
    [[nodiscard]] bool changedOutside() const;
    /// Fails while the document has a problem, as the engine would not take the file.
    [[nodiscard]] Result<void> save();

private:
    SourceDocument(DocumentSource source, const DocType& type, JsonDocument document)
        : source_(std::move(source)), type_(&type), document_(std::move(document)) {}

    DocumentSource source_; ///< Its path is not a link.
    const DocType* type_;
    JsonDocument document_;
};

/// In the order in which the user opened them.
struct OpenDocuments {
    std::vector<SourceDocument> all;
    std::size_t current = 0;

    [[nodiscard]] const SourceDocument* shown() const {
        return current < all.size() ? &all[current] : nullptr;
    }
    [[nodiscard]] SourceDocument* shown() { return current < all.size() ? &all[current] : nullptr; }
    [[nodiscard]] bool modified() const;
};

} // namespace kagami::editor

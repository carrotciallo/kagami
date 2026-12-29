// SPDX-License-Identifier: Apache-2.0
// The documents of the document panel: opens them, changes them, and lets the scene show a material
// before it is saved.
#include "cook_material.hpp"
#include "editor.hpp"

#include <kagami/core/json.hpp>

#include <algorithm>
#include <cstddef>
#include <system_error>
#include <utility>

namespace kagami::editor {
namespace {

using Tone = widgets::Toasts::Tone;

/// A material that nothing uses is not resident, and one with a problem stays as it was.
void showMaterial(Editor& e, const SourceDocument& open, const std::string& text) {
    if (open.kind() != "material" || open.isMeta() || !e.assets.findMaterial(open.asset())) {
        return;
    }
    const auto material = parseMaterial(text);
    if (!material) {
        return;
    }
    if (const auto shown = e.assets.editMaterial(*e.renderer, open.asset(), *material); !shown) {
        refuse(e, shown.error());
        return;
    }
    e.builder.keepHistory();
    e.redraw.sceneChanged();
}

} // namespace

Result<runtime::CookedMaterial> parseMaterial(const std::string& text) {
    return json::read(text).and_then(
        [](const auto& doc) { return cooker::parseMaterialAsset(yyjson_doc_get_root(doc.get())); });
}

void openDocument(Editor& e, const DocumentSource& source) {
    std::error_code error;
    const std::filesystem::path real = std::filesystem::weakly_canonical(source.path, error);
    auto& all = e.documents.all;
    auto open = std::ranges::find(all, real, &SourceDocument::path);
    if (open == all.end()) {
        auto document = SourceDocument::open(source);
        if (!document) {
            refuse(e, document.error());
            return;
        }
        all.push_back(std::move(*document));
        open = all.end() - 1;
    }
    e.documents.current = static_cast<std::size_t>(open - all.begin());
    e.shell->documents().reload("");
    e.shell->openPanel("document");
}

void closeDocument(Editor& e) {
    auto& [all, current] = e.documents;
    if (current >= all.size()) {
        return;
    }
    if (all[current].document().modified()) {
        showMaterial(e, all[current], all[current].document().savedText());
    }
    all.erase(all.begin() + static_cast<std::ptrdiff_t>(current));
    current = current == 0 ? 0 : current - 1;
    e.shell->documents().reload("");
}

void perform(Editor& e, const DocumentEdit& edit) {
    SourceDocument* open = e.documents.shown();
    if (open == nullptr) {
        return;
    }
    auto text = edit.change(open->document().text());
    if (!text) {
        e.shell->tell(text.error().message, Tone::Warning);
        e.shell->documents().reload();
        return;
    }
    open->document().change(edit.info, std::move(*text));
    e.shell->documents().reload(edit.select);
    showMaterial(e, *open, open->document().text());
    rehearseAgain(e);
}

void perform(Editor& e, const DocumentAction& action) {
    using Kind = DocumentAction::Kind;
    SourceDocument* open = e.documents.shown();
    if (open == nullptr) {
        return;
    }
    switch (action.kind) {
    case Kind::Show:
        e.documents.current = std::min(action.index, e.documents.all.size() - 1);
        e.shell->documents().reload("");
        return;
    case Kind::Close:
        leave(e, Editor::ClosedDocument{});
        return;
    case Kind::Undo:
        if (open->document().canUndo()) {
            open->document().undo();
        }
        break;
    case Kind::Redo:
        if (open->document().canRedo()) {
            open->document().redo();
        }
        break;
    }
    e.shell->documents().reload();
    showMaterial(e, *open, open->document().text());
    rehearseAgain(e);
}

void followDocuments(Editor& e) {
    for (SourceDocument& open : e.documents.all) {
        if (open.document().modified()) {
            showMaterial(e, open, open.document().text()); // The cook brought the saved one.
        } else if (open.changedOutside()) {
            if (auto now = SourceDocument::open(open.source())) { // Else it may be half written.
                open = std::move(*now);
            }
        }
    }
    e.shell->documents().reload();
}

} // namespace kagami::editor

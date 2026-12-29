// SPDX-License-Identifier: Apache-2.0
#pragma once

// The JSON sources that are open beside the scene (RFC 0006 §4 ED2, ED5 and ED6): their parts as a
// tree and the members of one part as properties. The owner of the documents makes the changes.

#include "actions.hpp"
#include "document_view.hpp"
#include "fields.hpp"
#include "floating.hpp"
#include "graph_view.hpp"
#include "labels.hpp"
#include "menu.hpp"
#include "properties.hpp"
#include "sequence_view.hpp"
#include "source_document.hpp"
#include "table.hpp"

#include <kagami/render_2d/ui.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::editor {

class DocumentPanel {
public:
    /// Fills `parent`, which is a column with a height of its own.
    DocumentPanel(render_2d::UiTree& tree, render_2d::UiNodeId parent, widgets::Hints& hints,
                  Language language);

    /// `documents` stay where they are. Calls reload().
    void setDocuments(const OpenDocuments& documents);
    /// What assets can be.
    void setSources(std::vector<SourceAsset> sources);
    /// After a change of the documents. Selects the part at `place`, if there is one.
    void reload(std::optional<std::string> place = std::nullopt);

    /// The image with this name shows the asset of the document; empty: there is none yet.
    void showPreview(const std::string& image);

    /// Of the sequence that plays in the scene.
    void showTime(double seconds, bool running);
    /// The state of the animation graph that plays, by its place in the list.
    void showState(std::optional<std::size_t> state);

    /// Whether the sound of the document plays.
    void showListening(bool playing);

    /// The language in which to show an interface: that of the selected strings, or the one that
    /// was selected before. Empty: its default.
    [[nodiscard]] const std::string& locale() const { return locale_; }
    /// The part of the document that is selected.
    [[nodiscard]] const std::string& place() const { return place_; }

    /// True if the event was for the panel.
    bool handle(const render_2d::UiEvent& event);
    /// Before each UiTree::layout(). True after a change.
    bool update();
    [[nodiscard]] std::vector<Action> takeActions() { return std::exchange(actions_, {}); }
    /// An asset that the user wants to name another; the answer goes to choose().
    [[nodiscard]] std::optional<std::vector<widgets::MenuItem>> takeQuestion();
    void choose(std::string_view choice);

private:
    using Change = std::function<Result<std::string>(const DocumentView&, const std::string& text)>;

    [[nodiscard]] const SourceDocument* shown() const {
        return documents_ == nullptr ? nullptr : documents_->shown();
    }
    [[nodiscard]] DocumentView viewOf(const SourceDocument& open, const std::string& text) const {
        return {open.type(), text, sources_, language_};
    }
    [[nodiscard]] std::string titleOf(const SourceDocument& open) const;
    void addHead(render_2d::UiNodeId panel, widgets::Hints& hints);
    void addPartBar(render_2d::UiNodeId parts, widgets::Hints& hints);
    void showHead();
    void showParts();
    void showTabs();
    /// The list or map that a new element goes into, with its place there.
    struct Target {
        std::string list;
        std::size_t index = 0;
    };
    [[nodiscard]] std::optional<Target> target() const;
    void add();
    void move(bool down);
    void remove();
    void rename(const std::string& name);
    /// Hands an edit to the owner of the documents, which selects the part at `select` then.
    void change(EditInfo info, Change change, std::optional<std::string> select = std::nullopt);
    /// Selects a part.
    void select(std::string place);
    /// Whether the document that is shown is a source of this kind, not its settings.
    [[nodiscard]] bool shows(std::string_view kind) const;
    /// Adds a transition between two states.
    void connect(const std::string& from, const std::string& to);
    void handleSequence(const SequenceView::Event& event);
    /// Offers the languages of an interface.
    void showLocales();
    void act(DocumentAction::Kind kind);
    bool press(std::string_view id);
    [[nodiscard]] std::string say(std::string_view english, std::string_view chinese) const {
        return editor::say(language_, english, chinese);
    }

    render_2d::UiTree* tree_;
    Language language_;
    const OpenDocuments* documents_ = nullptr;
    std::vector<SourceAsset> sources_;
    std::unique_ptr<widgets::Table> parts_;
    std::unique_ptr<widgets::PropertyGrid> grid_;
    std::unique_ptr<SequenceView> sequence_;
    std::unique_ptr<GraphView> graph_;
    std::unique_ptr<widgets::Menu> tabs_; ///< Of the open documents.
    std::vector<DocumentRow> rows_;
    std::string place_; ///< Of the selected part.
    std::string locale_;
    std::vector<std::string> locales_; ///< That have a button.
    std::string asking_;               ///< The place of the asset that takeQuestion() is about.
    bool running_ = false;             ///< The sequence.
    bool listening_ = false;
    bool question_ = false;
    std::uint64_t drag_ = 1; ///< The group of the edits of this drag.
    bool changed_ = false;   ///< Since update().
    std::vector<Action> actions_;
};

} // namespace kagami::editor

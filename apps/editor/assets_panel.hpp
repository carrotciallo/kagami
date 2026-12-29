// SPDX-License-Identifier: Apache-2.0
#pragma once

// The sources of the project (RFC 0006 §3.5): finds them, puts them into the scene, and shows who
// uses them and why one does not cook.

#include "actions.hpp"
#include "asset_browser.hpp"
#include "commands.hpp"
#include "fields.hpp"
#include "floating.hpp"
#include "labels.hpp"
#include "menu.hpp"
#include "table.hpp"

#include <kagami/render_2d/ui.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

/// What a drag from the panel carries.
inline constexpr std::string_view kCarriedAsset = "asset";

[[nodiscard]] render_2d::UiIcon iconOfKind(std::string_view kind);
/// A kind of assetKindOf() for the user.
[[nodiscard]] std::string labelOfKind(std::string_view kind, Language language);

class AssetsPanel {
public:
    /// Fills `parent`, which is a column with a height of its own.
    AssetsPanel(render_2d::UiTree& tree, render_2d::UiNodeId parent, widgets::Hints& hints,
                Language language);

    void setSources(std::vector<SourceAsset> sources);
    [[nodiscard]] const std::vector<SourceAsset>& sources() const { return sources_; }
    /// Lists files in place of the details of an asset; none closes the list.
    void showUses(std::string title, std::vector<AssetUse> uses);
    /// The image with this name shows the selected asset; empty: there is none yet.
    void showPreview(const std::string& image);
    /// The selected one, or null.
    [[nodiscard]] const SourceAsset* selected() const;
    /// The one that the button `node` carries, or null.
    [[nodiscard]] const SourceAsset* carried(std::string_view node) const;

    /// True if the event was for the panel.
    bool handle(const render_2d::UiEvent& event);
    /// Before each UiTree::layout(). True after a change.
    bool update();
    [[nodiscard]] std::vector<Action> takeActions() { return std::exchange(actions_, {}); }

private:
    void showRows();
    void showDetails();
    void act(AssetAction::Kind kind);
    bool press(std::string_view id);
    [[nodiscard]] std::string say(std::string_view english, std::string_view chinese) const {
        return editor::say(language_, english, chinese);
    }

    render_2d::UiTree* tree_;
    Language language_;
    std::vector<SourceAsset> sources_;
    std::vector<std::string> kinds_; ///< Of sources_, as the user filters by them.
    std::vector<AssetUse> files_;    ///< Of showUses().
    std::unique_ptr<widgets::SearchField> filter_;
    std::unique_ptr<widgets::Table> rows_;
    std::unique_ptr<widgets::Table> uses_;
    std::string kind_; ///< Only these; empty: all.
    std::optional<widgets::Menu> kindMenu_;
    widgets::Menu menu_; ///< Of an asset.
    render_2d::UiNodeId details_;
    bool changed_ = false; ///< Since update().
    std::vector<Action> actions_;
};

} // namespace kagami::editor

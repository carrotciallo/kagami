// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "commands.hpp"
#include "dock.hpp"
#include "entity_edits.hpp"
#include "fields.hpp"
#include "floating.hpp"
#include "gallery.hpp"
#include "gallery_data.hpp"
#include "gallery_dock.hpp"
#include "icons.hpp"
#include "inspector.hpp"
#include "kit.hpp"
#include "labels.hpp"
#include "menu.hpp"
#include "properties.hpp"
#include "scene_document.hpp"
#include "table.hpp"

#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/world.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::editor {

namespace icons = widgets::icons;
namespace theme = widgets::theme;
using widgets::Kit;

/// Of the selected entities.
struct EntityAction {
    enum class Kind : std::uint8_t { Duplicate, Copy, Cut, Remove } kind = Kind::Copy;
    std::vector<runtime::Entity> entities;
};
struct Create {
    NewEntity kind = NewEntity::Empty;
};
struct Paste {}; ///< The answer of the window comes to route().
struct PasteText {
    std::string text;
};
/// The scene camera goes to where the view is.
struct PlaceCamera {};
struct Undo {};
struct Redo {};
struct Save {
    bool overwrite = false; ///< What another program wrote.
    bool quit = false;      ///< Afterwards.
};
struct Quit {
    bool discard = false; ///< What is not saved.
};
/// What the user wants of the owner of the document.
using Action = std::variant<SceneEdit, EntityAction, Create, Paste, PasteText, PlaceCamera, Undo,
                            Redo, Save, Quit>;

/// Of the document, for the commands that need it.
struct DocumentState {
    bool canUndo = false;
    bool canRedo = false;
    bool modified = false;
    bool operator==(const DocumentState&) const = default;
};

/// The panels around the scene, which stands still. The owner of the document gets the actions;
/// selection and exposure belong to the view.
class Shell {
public:
    /// `title` names the scene.
    Shell(const runtime::Registry& scene, std::string_view title,
          const render_2d::FontLibrary& fonts, std::span<const render_2d::FontId> chain,
          render_2d::FontId numbers, Language language = Language::English);
    bool route(const platform::WindowEventPayload& event);
    /// `seconds` have passed since the last call. True when the cached draw list needs repainting.
    bool layout(platform::ResizeEvent viewport, float seconds = 0.0F);
    /// Since the last call. The steps of a drag come as one edit.
    [[nodiscard]] std::vector<Action> takeActions();
    /// Shows the scene again, after others than the values of a SceneEdit came into it.
    void reload();
    /// The inspector shows the values of the last one. Scrolls to it. None: the scene itself.
    void select(std::vector<runtime::Entity> entities);
    /// Those that fields can name.
    void setAssets(std::vector<AssetName> assets);
    /// What the outliner calls the first one, and how many others there are.
    [[nodiscard]] std::string nameOf(std::span<const runtime::Entity> entities) const;
    void show(const DocumentState& state);
    void tell(std::string text, widgets::Toasts::Tone tone);
    /// The file is another one than before; the answer is a Save, or nothing.
    void askOverwrite(const Save& save);
    /// The document is not saved; the answer is a Save, a Quit, or nothing.
    void askQuit();
    [[nodiscard]] std::string say(std::string_view english, std::string_view chinese) const;
    [[nodiscard]] float exposureOffset() const { return offset_; }
    /// Whether the user has asked for the view of the scene camera since the last call.
    [[nodiscard]] bool takeCameraReset() { return std::exchange(cameraReset_, false); }
    /// The pixels of the window that the panels leave to the scene, after layout(). Floating panels
    /// cover some of them. Empty when there is no room.
    [[nodiscard]] renderer::TargetRect sceneRect() const;
    /// Where the docked panels stand, for setPanels() of a later run.
    [[nodiscard]] std::string panelText() const { return dock_.layout().save(); }
    /// Fails, and changes nothing, if panelText() did not write `text`.
    Result<void> setPanels(std::string_view text);
    render_2d::UiTree& tree() { return tree_; }

private:
    /// What covers the scene.
    enum class Page : std::uint8_t { None, Components, Data, Docking };
    [[nodiscard]] std::vector<widgets::DockPanel> panels() const;
    [[nodiscard]] static widgets::DockLayout defaultLayout();
    void buildBar(std::string_view scene);
    void buildStage();
    void buildOutliner();
    void buildInspector();
    void buildExposure();
    /// Where a command shows, besides its key.
    enum class Place : std::uint8_t {
        FileMenu,
        EditMenu,
        CreateMenu,
        ViewMenu,
        ContextMenu,
        ToolBar,
        Palette
    };
    [[nodiscard]] std::vector<widgets::MenuItem> commands(Place place) const;
    void addShortcuts();
    /// Marks the commands that are on, and dims those that would do nothing.
    void showCommands();
    /// Fills the outliner with what the filter leaves.
    void showRows();
    /// Marks the rows of selection_.
    void markRows();
    void handleRows(const widgets::Table::Event& event);
    /// Fills the inspector with selection_, or with the settings of the scene.
    void showSelection();
    /// Hands an edit of the inspector to the owner of the document.
    void change(SceneEdit edit);
    /// Lets the user choose what `property` names; of a new `component`, unless that is empty.
    void openPicker(std::string property, std::string component);
    void openComponents();
    /// Scrolls the inspector to a section with the next layout.
    void reveal(std::string_view section);
    /// True if the user chose something.
    bool handlePickers(const render_2d::UiEvent& event);
    void handleInspector(const render_2d::UiEvent& event);
    void setExposure(float offset);
    void togglePage(Page page);
    /// In the view that shows now; each has its own panels.
    [[nodiscard]] bool panelShown(std::string_view panel) const;
    void togglePanel(std::string_view panel);
    void handle(const render_2d::UiEvent& action);
    /// A command, or another button of the panels.
    void activate(std::string_view id);
    /// If the command is one for the owner of the document.
    [[nodiscard]] std::optional<Action> actionOf(std::string_view id) const;
    [[nodiscard]] bool command(std::string_view id);
    /// True if the event answers a question.
    bool answer(const render_2d::UiEvent& event);
    void showDropped(const platform::FileDropEvent& drop);
    /// Below the bar in the work view, all of the window in the full view.
    [[nodiscard]] render_2d::UiRect dockArea() const;
    void place();
    void placeWork();
    void placeFull(float width, float height);
    /// Whether the pointer is over a panel, and not over the scene.
    [[nodiscard]] bool overPanel() const;

    const runtime::Registry* scene_;
    Language language_;
    render_2d::UiTree tree_;
    render_2d::UiNodeId root_ = Kit(tree_).add({}, {.id = "root"});
    widgets::Hints hints_{tree_};
    widgets::Dock dock_{tree_, root_, "dock", panels(), defaultLayout()}; ///< Of the work view.
    render_2d::UiNodeId stage_ =
        Kit(tree_).add(dock_.center(), {.id = "stage", .style = {.grow = 1}});
    /// The place of the scene, below the pages that cover it.
    render_2d::UiNodeId view_ = Kit(tree_).add(stage_, {.id = "scene", .style = {.grow = 1}});
    widgets::Toasts toasts_{tree_};
    widgets::Menu fileMenu_{tree_, "file-menu", commands(Place::FileMenu)};
    widgets::Menu editMenu_{tree_, "edit-menu", commands(Place::EditMenu)};
    widgets::Menu createMenu_{tree_, "create-menu", commands(Place::CreateMenu)};
    widgets::Menu contextMenu_{tree_, "context-menu", commands(Place::ContextMenu)};
    widgets::Menu viewMenu_{tree_, "view-menu", commands(Place::ViewMenu)};
    widgets::Dialog quitDialog_{
        tree_,
        "quit-dialog",
        say("Save the changes?", "保存更改吗？"),
        say("Changes that are not saved are lost.", "未保存的更改会丢失。"),
        {{.id = "quit-stay", .title = say("Cancel", "取消")},
         {.id = "quit-discard",
          .title = say("Discard", "不保存"),
          .look = widgets::ButtonLook::Danger},
         {.id = "quit-save", .title = say("Save", "保存"), .look = widgets::ButtonLook::Primary}}};
    widgets::Dialog overwriteDialog_{
        tree_,
        "overwrite-dialog",
        say("The file has changed", "文件已被修改"),
        say("Another program wrote this scene. To save it now loses what that program changed.",
            "另一个程序写过这个场景。现在保存会丢掉它的修改。"),
        {{.id = "overwrite-stay", .title = say("Cancel", "取消")},
         {.id = "overwrite-save",
          .title = say("Overwrite", "覆盖"),
          .look = widgets::ButtonLook::Danger}}};
    widgets::Palette palette_{tree_, "palette", commands(Place::Palette),
                              say("Find a command", "查找命令"),
                              say("No such command", "没有匹配的命令")};
    std::unique_ptr<widgets::ToolBar> toolBar_;
    std::unique_ptr<widgets::SearchField> filter_;
    std::unique_ptr<widgets::Table> rows_;
    std::unique_ptr<widgets::Gallery> gallery_;
    std::unique_ptr<widgets::DataGallery> data_;
    std::unique_ptr<widgets::DockGallery> docking_;
    Inspector inspector_{*scene_, language_};
    std::unique_ptr<widgets::PropertyGrid> grid_;
    widgets::Palette components_{tree_, "add-component-list", inspector_.components(),
                                 say("Find a component", "查找组件"),
                                 say("No such component", "没有匹配的组件")};
    widgets::Palette picker_{
        tree_, "picker", {}, say("Find by name", "按名称查找"), say("Nothing", "没有匹配的内容")};
    struct Picked {
        std::string property;
        std::string component; ///< That gets it, if it is new.
    };
    Picked picked_;                          ///< What picker_ is open for.
    std::vector<runtime::Entity> selection_; ///< None: the scene.
    std::vector<Action> actions_;            ///< For takeActions().
    std::uint64_t drag_ = 1; ///< The group of the edits of this drag or of this color.
    DocumentState document_;
    Save save_; ///< That overwriteDialog_ asks about.
    platform::ResizeEvent viewport_{};
    float offset_ = 0;
    bool cameraReset_ = false;
    bool findNext_ = false;     ///< The filter takes the focus once it is in its place.
    bool renameNext_ = false;   ///< So does the name in the inspector.
    std::string revealNext_;    ///< The section that the inspector scrolls to then.
    bool fullOutliner_ = false; ///< Shown in the full view.
    bool fullInspector_ = true;
    Page page_ = Page::None;
    bool full_ = false;
    bool moved_ = true; ///< The panels need new places.
    bool dirty_ = true;
};

} // namespace kagami::editor

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "actions.hpp"
#include "agents_panel.hpp"
#include "assets_panel.hpp"
#include "commands.hpp"
#include "console_panel.hpp"
#include "dock.hpp"
#include "document_panel.hpp"
#include "fields.hpp"
#include "floating.hpp"
#include "frame_statistics.hpp"
#include "gallery.hpp"
#include "gallery_data.hpp"
#include "gallery_dock.hpp"
#include "icons.hpp"
#include "kit.hpp"
#include "labels.hpp"
#include "light_meter.hpp"
#include "menu.hpp"
#include "properties.hpp"
#include "scene_document.hpp"
#include "table.hpp"
#include "viewport.hpp"

#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/world.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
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

/// The panels below the scene. In the full view one of them shows at most.
inline constexpr std::array<std::string_view, 5> kTrayPanels{"assets", "document", "console",
                                                             "profiler", "agents"};

/// Of the document, for the commands that need it.
struct DocumentState {
    bool canUndo = false;
    bool canRedo = false;
    bool modified = false;
    bool operator==(const DocumentState&) const = default;
};

/// Of the project, for the menus.
struct ProjectState {
    std::string title;                     ///< Empty: none is open.
    std::vector<widgets::MenuItem> scenes; ///< Their ids are the GUIDs.
    std::vector<std::filesystem::path> recent;
    std::filesystem::path packages; ///< Where they go, unless the user says otherwise.
};

/// Of the play world.
enum class PlayState : std::uint8_t { None, Running, Paused };

/// The panels around the scene, which stands still. The owner of the document gets the actions;
/// selection and exposure belong to the view.
class Shell {
public:
    /// `title` names the scene.
    Shell(const runtime::Registry& scene, std::string_view title,
          const render_2d::FontLibrary& fonts, std::span<const render_2d::FontId> chain,
          render_2d::FontId numbers, Language language = Language::English);
    /// Shows another scene, or the same one in another world. Without a document its entities
    /// can be looked at and changed, but there are no groups, instances or tools. An empty `title`
    /// leaves the one that is shown.
    void setScene(const runtime::Registry& scene, const SceneDocument* document,
                  std::string_view title);
    bool route(const platform::WindowEventPayload& event);
    /// `seconds` have passed since the last call. True when the cached draw list needs repainting.
    bool layout(platform::ResizeEvent viewport, float seconds = 0.0F);
    /// Since the last call. The steps of a drag come as one edit.
    [[nodiscard]] std::vector<Action> takeActions();
    /// Shows the scene again, after others than the values of a SceneEdit came into it.
    void reload();
    /// The inspector shows the values of the last one. Scrolls to it. None: the scene itself.
    void select(std::vector<runtime::Entity> entities);
    /// The answer to a Pick; no entity where nothing is.
    void showPicked(runtime::Entity entity, bool extend);
    [[nodiscard]] const std::vector<runtime::Entity>& selection() const { return selection_; }
    [[nodiscard]] bool panelShown(std::string_view panel) const;
    /// Brings a panel to the front.
    void openPanel(std::string_view panel);
    [[nodiscard]] AssetsPanel& assets() { return *assets_; }
    [[nodiscard]] AgentsPanel& agents() { return *agents_; }
    [[nodiscard]] ConsolePanel& console() { return *console_; }
    [[nodiscard]] DocumentPanel& documents() { return *documents_; }
    /// The image with this name shows the asset that is selected or edited; empty: there is none.
    void showPicture(const std::string& image);
    /// The sources of the project, for the panels that list them.
    void setSources(std::vector<SourceAsset> sources);
    /// Whether undo and save mean the document of the panel, as the user worked in it last.
    [[nodiscard]] bool editsDocument() const;
    /// Lets the user choose a source to stand for `asset` everywhere.
    void askReplacement(const SourceAsset& asset);
    /// The times and the numbers of a frame, while a panel shows them.
    void showFrame(const renderer::GpuStats& stats, double timestampPeriodNs, float milliseconds);
    [[nodiscard]] Viewport& viewport() { return sceneView_; }
    [[nodiscard]] const Viewport& viewport() const { return sceneView_; }
    /// Those that fields can name.
    void setAssets(std::vector<AssetName> assets);
    /// What the outliner calls the first one, and how many others there are.
    [[nodiscard]] std::string nameOf(std::span<const runtime::Entity> entities) const;
    void show(const DocumentState& state);
    void showProject(ProjectState project);
    /// `program`: the own program of the game runs.
    void showPlay(PlayState state, bool program);
    /// Whether the pointer is over a panel, and not over the scene.
    [[nodiscard]] bool overPanel() const;
    void tell(std::string text, widgets::Toasts::Tone tone);
    /// The file is another one than before; the answer is a Save, or nothing.
    void askOverwrite(const Save& save);
    /// The document is not saved and would be lost; the answer is a Save, a Leave, or nothing.
    void askLeave();
    /// Whether the user has still to answer askLeave() or askOverwrite().
    [[nodiscard]] bool asking() const { return quitDialog_.isOpen() || overwriteDialog_.isOpen(); }
    /// A crash left changes, the last one named `edit`; the answer is a Recover.
    void askRecover(std::string_view edit);
    [[nodiscard]] std::string say(std::string_view english, std::string_view chinese) const;
    [[nodiscard]] float exposureOffset() const { return offset_; }
    /// The luminance under the pointer, and the exposure of the last frame.
    void showLight(std::optional<float> nits, float ev100);
    /// How far the reference is, from 0 to 1, while the view compares with it.
    void showReference(float done);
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
    [[nodiscard]] std::string modeText() const;
    [[nodiscard]] static widgets::DockLayout defaultLayout();
    void buildBar(std::string_view scene);
    void buildStage();
    void buildOutliner();
    void buildInspector();
    void buildTray();
    void buildExposure();
    /// Where a command shows, besides its key.
    enum class Place : std::uint8_t {
        FileMenu,
        EditMenu,
        CreateMenu,
        PlayMenu,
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
    /// Takes the selection of the rows.
    void selectRows();
    /// Rows were dropped onto another one.
    void regroup(const widgets::Table::Event& event);
    [[nodiscard]] widgets::Table::Row rowOf(runtime::Entity entity, std::uint8_t level) const;
    /// The scene with its groups and prefab instances.
    void addSource(std::vector<widgets::Table::Row>& rows);
    void addInstance(std::vector<widgets::Table::Row>& rows,
                     const runtime::PrefabInstance& instance, std::uint8_t level);
    void addGroup(std::vector<widgets::Table::Row>& rows, const runtime::SceneGroup& group,
                  std::uint8_t level);
    [[nodiscard]] std::string nameOf(const runtime::PrefabInstance& instance) const;
    /// The prefab instance that the selection is all of.
    [[nodiscard]] const runtime::PrefabInstance* selectedInstance() const;
    /// Fills the inspector with selection_, or with the settings of the scene.
    void showSelection();
    /// Hands an edit of the inspector to the owner of the document.
    void change(SceneEdit edit);
    /// Lets the user choose what `property` names; of a new `component`, unless that is empty.
    void openPicker(std::string property, std::string component);
    void openComponents();
    /// Scrolls the inspector to a section with the next layout.
    void reveal(std::string_view section);
    void pickScene();
    void pickProject();
    void picked(const std::string& choice);
    /// True if the user chose something.
    bool handlePickers(const render_2d::UiEvent& event);
    void handleInspector(const render_2d::UiEvent& event);
    void setExposure(float offset);
    void togglePage(Page page);
    /// In the view that shows now; each has its own panels.
    void togglePanel(std::string_view panel);
    void handle(const render_2d::UiEvent& action);
    /// A command, or another button of the panels.
    void activate(std::string_view id);
    /// If the command is one for the owner of the document.
    [[nodiscard]] std::optional<Action> actionOf(std::string_view id) const;
    [[nodiscard]] bool command(std::string_view id);
    /// Of the tools and of what the viewport shows.
    [[nodiscard]] bool viewCommand(std::string_view id);
    /// Of the project and its scenes.
    [[nodiscard]] bool projectCommand(std::string_view id);
    /// Of the groups and the prefabs.
    [[nodiscard]] bool prefabCommand(std::string_view id);
    void groupSelection();
    /// Of what shows around and over the scene.
    [[nodiscard]] bool panelCommand(std::string_view id);
    /// Lets the user write another name for what is selected.
    void rename();
    /// Which question question_ asks.
    enum class Question : std::uint8_t {
        PrefabName,
        GroupName,
        InstanceName,
        SceneName,
        MaterialName,
        ProjectPath,
        PackagePath,
        EmptyProject, ///< The directory for a new one.
        RoomProject,
        DioramaProject
    };
    void ask(Question question, std::string title, std::string text, std::string input);
    /// For another name of the selected group or instance.
    void askName();
    void answered(const std::string& text);
    /// True if the event answers a question.
    bool answer(const render_2d::UiEvent& event);
    /// Hands an event to the viewport, and takes what it wants.
    bool routeView(const platform::WindowEventPayload& event);
    void showDropped(const platform::FileDropEvent& drop);
    /// Of the panels that have a class of their own. True if the event was for one of them.
    bool handlePanels(const render_2d::UiEvent& event);
    /// An asset was dropped onto the scene.
    void placeCarried(std::string_view node);
    /// Below the bar in the work view, all of the window in the full view.
    [[nodiscard]] render_2d::UiRect dockArea() const;
    void place();
    void placeWork();
    void placeFull(float width, float height);

    const runtime::Registry* scene_;
    const SceneDocument* document_ = nullptr; ///< Of scene_, while that is the edit world.
    Language language_;
    render_2d::UiTree tree_;
    Viewport sceneView_{*scene_};
    render_2d::UiNodeId root_ = Kit(tree_).add({}, {.id = "root"});
    widgets::Hints hints_{tree_};
    widgets::Dock dock_{tree_, root_, "dock", panels(), defaultLayout()}; ///< Of the work view.
    render_2d::UiNodeId stage_ =
        Kit(tree_).add(dock_.center(), {.id = "stage", .style = {.grow = 1}});
    /// The place of the scene, below the pages that cover it.
    render_2d::UiNodeId view_ = Kit(tree_).add(
        stage_, {.id = "scene", .style = {.grow = 1}, .accepts = std::string(kCarriedAsset)});
    widgets::Toasts toasts_{tree_};
    widgets::Menu fileMenu_{tree_, "file-menu", commands(Place::FileMenu)};
    widgets::Menu editMenu_{tree_, "edit-menu", commands(Place::EditMenu)};
    widgets::Menu createMenu_{tree_, "create-menu", commands(Place::CreateMenu)};
    widgets::Menu contextMenu_{tree_, "context-menu", commands(Place::ContextMenu)};
    widgets::Menu playMenu_{tree_, "play-menu", commands(Place::PlayMenu)};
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
        say("Another program wrote this file. To save it now loses what that program changed.",
            "另一个程序写过这个文件。现在保存会丢掉它的修改。"),
        {{.id = "overwrite-stay", .title = say("Cancel", "取消")},
         {.id = "overwrite-save",
          .title = say("Overwrite", "覆盖"),
          .look = widgets::ButtonLook::Danger}}};
    widgets::Dialog recoverDialog_{tree_,
                                   "recover-dialog",
                                   say("Restore the changes?", "恢复更改吗？"),
                                   "",
                                   {{.id = "recover-drop",
                                     .title = say("Discard", "丢弃"),
                                     .look = widgets::ButtonLook::Danger},
                                    {.id = "recover-restore",
                                     .title = say("Restore", "恢复"),
                                     .look = widgets::ButtonLook::Primary}}};
    widgets::Dialog question_{
        tree_,
        "question",
        "",
        "",
        {{.id = "question-cancel", .title = say("Cancel", "取消")},
         {.id = "question-ok", .title = say("OK", "确定"), .look = widgets::ButtonLook::Primary}}};
    Question asked_ = Question::PrefabName;
    widgets::Palette palette_{tree_, "palette", commands(Place::Palette),
                              say("Find a command", "查找命令"),
                              say("No such command", "没有匹配的命令")};
    std::unique_ptr<widgets::ToolBar> toolBar_;
    std::unique_ptr<LightMeter> meter_;
    std::optional<float> comparison_; ///< The part of the reference that shows.
    std::unique_ptr<widgets::SearchField> filter_;
    std::unique_ptr<widgets::Table> rows_;
    std::unique_ptr<AssetsPanel> assets_;
    std::unique_ptr<DocumentPanel> documents_;
    std::unique_ptr<ConsolePanel> console_;
    std::unique_ptr<AgentsPanel> agents_;
    std::unique_ptr<app::FrameStatistics> profiler_;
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
        enum class What : std::uint8_t {
            Asset,
            Scene,
            Project,
            Replacement,
            Document
        } what = What::Asset;
        std::string property;
        std::string component; ///< That gets it, if it is new.
        Guid asset;            ///< To replace.
    };
    Picked picked_;                          ///< What picker_ is open for.
    std::vector<runtime::Entity> selection_; ///< None: the scene.
    std::uint64_t group_ = 0;                ///< The group whose row is selected; 0: none.
    std::map<widgets::Table::Key, std::vector<runtime::Entity>> held_; ///< By rows of groups.
    std::vector<Action> actions_;                                      ///< For takeActions().
    std::uint64_t drag_ = 1; ///< The group of the edits of this drag or of this color.
    DocumentState state_;
    PlayState play_ = PlayState::None;
    bool program_ = false;
    ProjectState project_;
    Save save_; ///< That overwriteDialog_ asks about.
    platform::ResizeEvent viewport_{};
    float offset_ = 0;
    bool cameraReset_ = false;
    bool findNext_ = false;   ///< The filter takes the focus once it is in its place.
    bool inDocument_ = false; ///< The user pressed something in its panel last.
    bool renameNext_ = false; ///< So does the name in the inspector.
    std::string revealNext_;  ///< The section that the inspector scrolls to then.
    /// Shown in the full view; of those at the bottom one at most.
    std::set<std::string, std::less<>> fullPanels_{"inspector"};
    Page page_ = Page::None;
    bool full_ = false;
    bool moved_ = true; ///< The panels need new places.
    bool dirty_ = true;
};

} // namespace kagami::editor

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dock.hpp"
#include "fields.hpp"
#include "floating.hpp"
#include "gallery.hpp"
#include "gallery_data.hpp"
#include "gallery_dock.hpp"
#include "icons.hpp"
#include "kit.hpp"
#include "menu.hpp"

#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/world.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

namespace icons = widgets::icons;
namespace theme = widgets::theme;
using widgets::Kit;
using widgets::NumberField;

enum class Language : std::uint8_t { English, Chinese };

/// The panels around the scene, which stands still. Edits come out as commands for the owner of the
/// world; selection and exposure belong to the view.
class Shell {
public:
    /// `title` names the scene.
    Shell(const runtime::Registry& scene, std::string_view title,
          const render_2d::FontLibrary& fonts, std::span<const render_2d::FontId> chain,
          Language language = Language::English);
    bool route(const platform::WindowEventPayload& event);
    /// `seconds` have passed since the last call. True when the cached draw list needs repainting.
    bool layout(platform::ResizeEvent viewport, float seconds = 0.0F);
    /// What the user changed since the last call, at most two per entity.
    [[nodiscard]] std::vector<runtime::Command> takeCommands();
    /// Shows the values of the scene again, after it refused a command.
    void reload();
    [[nodiscard]] float exposureOffset() const { return offset_; }
    /// The pixels of the window that the panels leave to the scene, after layout(). Floating panels
    /// cover some of them. Empty when there is no room.
    [[nodiscard]] renderer::TargetRect sceneRect() const;
    /// Where the docked panels stand, for setPanels() of a later run.
    [[nodiscard]] std::string panelText() const { return dock_.layout().save(); }
    /// Fails, and changes nothing, if panelText() did not write `text`.
    Result<void> setPanels(std::string_view text);
    render_2d::UiTree& tree() { return tree_; }

private:
    struct Edit {
        runtime::Entity entity;
        std::optional<runtime::Transform> transform;
        std::optional<runtime::Light> light;
    };
    enum class Field : std::uint8_t {
        PositionX,
        PositionY,
        PositionZ,
        RotationX,
        RotationY,
        RotationZ,
        ScaleX,
        ScaleY,
        ScaleZ,
        Intensity,
        Red,
        Green,
        Blue,
        InnerCone,
        OuterCone,
        Width,
        Height
    };
    /// What covers the scene.
    enum class Page : std::uint8_t { None, Components, Data, Docking };
    struct Group {
        std::string id;
        std::vector<runtime::Entity> entities;
        bool open = true;
    };
    struct Section {
        std::string id;
        bool open = true;
    };

    [[nodiscard]] std::string say(std::string_view english, std::string_view chinese) const;
    [[nodiscard]] std::vector<widgets::DockPanel> panels() const;
    [[nodiscard]] static widgets::DockLayout defaultLayout();
    void buildBar(std::string_view scene);
    void buildStage();
    void buildOutliner();
    void buildInspector();
    void buildExposure();
    [[nodiscard]] std::vector<widgets::MenuItem> viewItems() const;
    [[nodiscard]] std::vector<widgets::MenuItem> objectItems() const;
    void addRow(render_2d::UiNodeId parent, runtime::Entity entity);
    render_2d::UiNodeId addSection(render_2d::UiNodeId parent, const std::string& id,
                                   std::string title);
    /// A row of numbers behind a label; the ids of the fields follow Field.
    void addNumbers(render_2d::UiNodeId parent, const std::string& id, std::string label,
                    std::vector<NumberField::Desc> numbers);

    void select(runtime::Entity entity);
    void mark(runtime::Entity entity, bool selected);
    /// Puts the values of current_ into the fields.
    void showFields();
    void changed(Field field);
    /// Leaves `edit` for takeCommands().
    void queue(const Edit& edit);
    void filterRows();
    void setExposure(float offset);
    void togglePage(Page page);
    /// In the view that shows now; each has its own panels.
    [[nodiscard]] bool panelShown(std::string_view panel) const;
    void togglePanel(std::string_view panel);
    void activate(std::string_view id);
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
    widgets::Menu viewMenu_{tree_, "view-menu", viewItems()};
    widgets::Menu objectMenu_{tree_, "object-menu", objectItems()};
    std::unique_ptr<widgets::SearchField> filter_;
    std::unique_ptr<widgets::Gallery> gallery_;
    std::unique_ptr<widgets::DataGallery> data_;
    std::unique_ptr<widgets::DockGallery> docking_;
    std::vector<NumberField> fields_; ///< In the order of Field.
    std::vector<Group> groups_;
    std::vector<Section> sections_;
    std::vector<Edit> originals_; ///< Of entities with an edit.
    std::vector<Edit> pending_;
    Edit current_;
    platform::ResizeEvent viewport_{};
    float offset_ = 0;
    bool fullOutliner_ = false; ///< Shown in the full view.
    bool fullInspector_ = true;
    Page page_ = Page::None;
    bool full_ = false;
    bool moved_ = true; ///< The panels need new places.
    bool dirty_ = true;
};

} // namespace kagami::editor

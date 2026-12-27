// SPDX-License-Identifier: Apache-2.0
#include "gallery_dock.hpp"

#include "kit.hpp"

#include <array>
#include <format>
#include <string_view>
#include <vector>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiNodeId;

namespace {

const std::vector<DockPanel>& panels() {
    static const std::vector<DockPanel> all{
        {.id = "scene", .title = "Scene 场景"},    {.id = "assets", .title = "Assets"},
        {.id = "inspector", .title = "Inspector"}, {.id = "console", .title = "Console"},
        {.id = "frame", .title = "Frame times"},   {.id = "history", .title = "History"}};
    return all;
}

DockLayout sampleLayout() {
    DockLayout layout;
    layout.dock("console", DockEdge{.side = DockSide::Bottom, .size = 150});
    layout.dock("scene", DockEdge{.side = DockSide::Left, .size = 190});
    layout.dock("inspector", DockEdge{.side = DockSide::Right, .size = 210});
    layout.dock("assets", DockBeside{.node = layout.groupOf("scene").value_or(0),
                                     .side = DockSide::Bottom,
                                     .size = 260});
    layout.dock("frame", DockInto{.node = layout.groupOf("console").value_or(0), .index = 1});
    layout.setOpen("console", true);
    layout.dock("history", DockFloat{.rect = {250, 60, 200, 190}});
    return layout;
}

} // namespace

DockGallery::DockGallery(ui::UiTree& tree, UiNodeId parent, Toasts& toasts)
    : tree_(&tree), toasts_(&toasts), parent_(parent),
      dock_(tree, parent, "sample-dock", panels(), sampleLayout()),
      search_(tree,
              Kit(tree).add(dock_.body("assets"),
                            {.id = "sample-assets-head", .style = {.padding = 8}}),
              "sample-search", "Find by name"),
      saved_(dock_.layout().save()) {
    addPanels();
}

void DockGallery::addPanels() {
    Kit kit(*tree_);
    const auto lines = [&](std::string_view panel, const std::vector<std::string>& texts) {
        const auto list =
            kit.add(dock_.body(panel), {.id = std::format("sample-{}", panel),
                                        .style = {.padding = 8, .paddingX = 2, .gap = 8}});
        for (std::size_t i = 0; i < texts.size(); ++i) {
            kit.text(list, std::format("sample-{}-{}", panel, i), texts[i],
                     i == 0 ? theme::kText : theme::kSecondary);
        }
    };
    lines("scene", {"Garden 花园", "Pavilion", "Pond", "Lantern 灯笼", "Sun"});
    lines("assets", {"roof.glb", "stone.ktx2", "water.ogg"});
    lines("inspector", {"Lantern 灯笼", "Position 1.25 0.00 -3.50", "Strength 1200 cd"});
    lines("console", {"Scene loaded in 1.8 s", "412 textures, 96 meshes", "Shaders are ready"});
    lines("frame", {"GPU 7.1 ms", "CPU 2.4 ms"});
    lines("history", {"Move Lantern", "Color of Sun", "Rename Pond", "Delete Stone 12",
                      "Add Lantern", "Move Pavilion", "Scale Stone 3", "Move Stone 3"});

    const auto view = kit.add(dock_.center(), {.id = "sample-view",
                                               .style = {.padding = 12,
                                                         .gap = 8,
                                                         .grow = 1,
                                                         .mainAlign = ui::UiAlign::End,
                                                         .crossAlign = ui::UiAlign::Center},
                                               .height = 1,
                                               .paint = {.fill = theme::kField}});
    const auto row = kit.add(
        view, {.id = "sample-buttons", .style = {.gap = 8, .direction = ui::UiDirection::Row}});
    kit.button(row, "sample-save", "Save layout");
    kit.button(row, "sample-restore", "Restore");
}

void DockGallery::restore() {
    std::vector<std::string> ids;
    for (const DockPanel& panel : panels()) {
        ids.push_back(panel.id);
    }
    auto layout = DockLayout::parse(saved_, ids);
    if (!layout) {
        toasts_->show(layout.error().message, Toasts::Tone::Danger);
        return;
    }
    dock_.setLayout(std::move(*layout));
}

void DockGallery::handle(const ui::UiEvent& event) {
    if (dock_.handle(event) || search_.handle(event) || event.kind != ui::UiEventKind::Activate) {
        return;
    }
    if (event.id == "sample-save") {
        saved_ = dock_.layout().save();
        toasts_->show("Layout saved", Toasts::Tone::Good);
    } else if (event.id == "sample-restore") {
        restore();
    }
}

bool DockGallery::update(double scale) {
    const auto pixels = tree_->rect(parent_);
    if (!pixels) {
        return false;
    }
    const auto logical = static_cast<float>(scale);
    return dock_.update({0, 0, pixels->width / logical, pixels->height / logical});
}

} // namespace kagami::widgets

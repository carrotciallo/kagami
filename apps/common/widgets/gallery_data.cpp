// SPDX-License-Identifier: Apache-2.0
#include "gallery_data.hpp"

#include "icons.hpp"
#include "kit.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <ranges>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiDirection;
using ui::UiNodeId;

namespace {

UiNodeId addHalf(ui::UiTree& tree, UiNodeId page, std::string id) {
    return Kit(tree).add(page, {.id = std::move(id),
                                .style = {.gap = 12, .grow = 1, .direction = UiDirection::Row},
                                .height = 1});
}

/// A frame for a component; without a width it takes the rest of the row.
UiNodeId addFrame(ui::UiTree& tree, UiNodeId row, std::string id, float width) {
    return Kit(tree).add(
        row, {.id = std::move(id),
              .style = {.padding = 1, .grow = width > 0.0F ? 0.0F : 1.0F},
              .width = std::max(width, 1.0F),
              .paint = {.fill = theme::kPanel, .border = theme::kEdge, .borderWidth = 1.0F}});
}

std::vector<Table::Row> outlinerRows() {
    std::vector<Table::Row> rows{
        {.key = 1, .cells = {"Garden 花园"}, .icon = icons::kEntity},
        {.key = 2, .cells = {"Pavilion"}, .icon = icons::kModel, .level = 1},
        {.key = 3, .cells = {"Roof"}, .icon = icons::kModel, .level = 2},
        {.key = 4, .cells = {"Columns"}, .icon = icons::kModel, .level = 2},
        {.key = 5, .cells = {"Lantern 灯笼"}, .icon = icons::kSpot, .level = 3},
        {.key = 6, .cells = {"Pond"}, .icon = icons::kModel, .level = 1},
        {.key = 7, .cells = {"Sun"}, .icon = icons::kSun},
        {.key = 8, .cells = {"Window light"}, .icon = icons::kRect},
        {.key = 9, .cells = {"Stones"}, .icon = icons::kEntity}};
    for (Table::Key key = 10; key < 60; ++key) {
        rows.push_back({.key = key,
                        .cells = {std::format("Stone {}", key - 9)},
                        .icon = icons::kModel,
                        .level = 1});
    }
    return rows;
}

std::string sizeOf(std::uint64_t bytes) {
    const auto kib = static_cast<double>(bytes) / 1024.0;
    return kib < 1024.0 ? std::format("{:.0f} KiB", kib) : std::format("{:.1f} MiB", kib / 1024.0);
}

std::vector<PropertySection> sampleProperties() {
    const Numbers position{.values = {1.25, 0.0, -3.5}};
    const Numbers scale{.values = {1.0, 1.0, 1.0}, .least = 0.001};
    const Numbers cone{.values = {24.0, 32.0},
                       .step = 0.25,
                       .decimals = 1,
                       .least = 0,
                       .most = 180,
                       .labels = VectorField::Labels::None};
    const Numbers strength{
        .values = {1200.0}, .step = 0.005, .decimals = 0, .least = 0, .relative = true};
    return {{.id = "transform",
             .title = "Transform",
             .properties = {{.id = "position", .label = "Position m", .value = position},
                            {.id = "scale", .label = "Scale", .value = scale}}},
            {.id = "light",
             .title = "Light 光源",
             .properties = {{.id = "name", .label = "Name", .value = std::string("Lantern 灯笼")},
                            {.id = "kind",
                             .label = "Kind",
                             .value = Option{.options = {"Sun", "Spot", "Rect"}, .selected = 1}},
                            {.id = "color", .label = "Color", .value = Color{1.0, 0.62, 0.23}},
                            {.id = "strength", .label = "Strength cd", .value = strength},
                            {.id = "cone", .label = "Cone °", .value = cone},
                            {.id = "shadows", .label = "Shadows", .value = true},
                            {.id = "profile",
                             .label = "Profile",
                             .value = std::string("none"),
                             .enabled = false}}}};
}

Property& propertyOf(std::vector<PropertySection>& sections, const std::string& id) {
    for (PropertySection& section : sections) {
        const auto found = std::ranges::find(section.properties, id, &Property::id);
        if (found != section.properties.end()) {
            return *found;
        }
    }
    std::unreachable();
}

} // namespace

DataGallery::DataGallery(ui::UiTree& tree, UiNodeId parent, Toasts& toasts)
    : toasts_(&toasts), defaults_(sampleProperties()), properties_(defaults_),
      page_(Kit(tree).add(
          parent,
          {.id = "data-page", .style = {.padding = 16, .gap = 12, .grow = 1}, .height = 1})),
      lists_(addHalf(tree, page_, "data-lists")), details_(addHalf(tree, page_, "data-details")),
      outliner_(tree, addFrame(tree, lists_, "data-outliner-frame", 230),
                {.id = "data-outliner",
                 .columns = {{}},
                 .header = false,
                 .tree = true,
                 .multiple = true,
                 .carries = "entity"}),
      table_(tree, addFrame(tree, lists_, "data-table-frame", 0),
             {.id = "data-table",
              .columns = {{.title = "Name 名称", .sortable = true},
                          {.title = "Kind", .width = 90, .sortable = true},
                          {.title = "Size", .width = 90, .number = true, .sortable = true}},
              .multiple = true}),
      grid_(tree, addFrame(tree, details_, "data-grid-frame", 330), "data-grid"),
      graph_(tree,
             Kit(tree).add(addFrame(tree, details_, "data-graph-frame", 0),
                           {.id = "data-graph-room", .style = {.padding = 8}}),
             {.id = "data-graph",
              .title = "Frame",
              .unit = "ms",
              .series = {{.title = "GPU", .color = theme::kAccent},
                         {.title = "CPU", .color = theme::kAxisZ}},
              .samples = 120}) {
    outliner_.setRows(outlinerRows());
    outliner_.select(5);
    constexpr std::array kKinds{"Model", "Texture", "Sound", "Scene"};
    for (std::size_t i = 0; i < kAssets; ++i) {
        assets_.push_back({.name = std::format("asset_{:05}", i),
                           .kind = kKinds[(i * 7) % kKinds.size()],
                           .bytes = 2048 + (((i * 7'919) % 9'973) * 1'337)});
    }
    showAssets();
    showProperties();
    for (int i = 0; i < 100; ++i) {
        const auto wave = static_cast<float>(std::sin(i * 0.21));
        push(7.0F + wave + (i % 37 == 0 ? 6.0F : 0.0F));
    }
}

void DataGallery::push(float milliseconds) {
    graph_.push(std::array{milliseconds, milliseconds * 0.4F});
}

void DataGallery::showAssets() {
    auto order = std::ranges::to<std::vector>(std::views::iota(std::size_t{0}, assets_.size()));
    if (const auto sort = table_.sort()) {
        const auto less = [&](std::size_t a, std::size_t b) {
            const Asset& x = assets_[a];
            const Asset& y = assets_[b];
            if (sort->column == 2) {
                return x.bytes < y.bytes;
            }
            return sort->column == 1 ? x.kind < y.kind : x.name < y.name;
        };
        std::ranges::stable_sort(order, [&](std::size_t a, std::size_t b) {
            return sort->descending ? less(b, a) : less(a, b);
        });
    }
    std::vector<Table::Row> rows;
    rows.reserve(order.size());
    for (const std::size_t i : order) {
        const Asset& asset = assets_[i];
        rows.push_back({.key = i, .cells = {asset.name, asset.kind, sizeOf(asset.bytes)}});
    }
    table_.setRows(std::move(rows));
}

void DataGallery::showProperties() {
    for (PropertySection& section : properties_) {
        for (Property& property : section.properties) {
            property.changed = property.value != propertyOf(defaults_, property.id).value;
        }
    }
    grid_.show(properties_);
}

void DataGallery::edit(const PropertyEdit& edit) {
    propertyOf(properties_, edit.id).value =
        edit.value ? *edit.value : propertyOf(defaults_, edit.id).value;
    showProperties();
}

void DataGallery::handleTree(const Table::Event& event) {
    switch (event.change) {
    case Table::Change::Open:
        toasts_->show(std::format("Opened row {}", event.row.value_or(0)), Toasts::Tone::Info);
        return;
    case Table::Change::Move:
        toasts_->show(std::format("Moved row {} onto {}", event.row.value_or(0),
                                  event.onto ? std::format("row {}", *event.onto) : "the scene"),
                      Toasts::Tone::Info);
        return;
    case Table::Change::Selection:
    case Table::Change::Menu:
    case Table::Change::Sort:
        return;
    }
}

void DataGallery::handle(const ui::UiEvent& event) {
    if (const auto change = outliner_.handle(event)) {
        handleTree(*change);
    }
    const auto change = table_.handle(event);
    if (change && change->change == Table::Change::Sort) {
        showAssets();
    }
    if (const auto edited = grid_.handle(event)) {
        edit(*edited);
    }
}

bool DataGallery::update() {
    const std::array changed{outliner_.update(), table_.update(), graph_.update()};
    return std::ranges::contains(changed, true);
}

} // namespace kagami::widgets

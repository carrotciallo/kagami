// SPDX-License-Identifier: Apache-2.0
#include "trial.hpp"

#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <charconv>
#include <format>
#include <utility>

namespace kagami::editor {
namespace {
namespace ui = render_2d;
using ui::UiKind;
using ui::UiNodeDesc;
using ui::UiNodeId;

constexpr std::uint32_t kAccent = 0xF0AD45FFU;
constexpr std::uint32_t kText = 0xD6D6D6FFU;
constexpr std::uint32_t kMuted = 0xA4A4A4FFU;
constexpr std::uint32_t kPanel = 0x242424FFU;
constexpr std::uint32_t kHeader = 0x1C1C1CFFU;

std::string rowId(runtime::Entity entity) {
    return std::format("row-{}", entity.packed());
}

std::string label(const runtime::Registry& scene, runtime::Entity entity) {
    const auto name = runtime::nameOf(scene, entity);
    return name.empty() ? std::format("Entity {}", entity.index()) : std::string(name);
}
} // namespace

Trial::Trial(const runtime::Registry& scene, const ui::FontLibrary& fonts,
             std::span<const ui::FontId> chain)
    : scene_(scene), tree_(fonts, chain, scene.size() + 32U) {
    const auto add = [this](UiNodeId parent, UiNodeDesc desc) {
        const auto id = tree_.add(parent, std::move(desc));
        KAGAMI_ASSERT(id.has_value(), "invalid editor trial layout");
        return *id;
    };
    const auto text = [&](UiNodeId parent, std::string id, std::string title,
                          std::uint32_t color = kText) {
        return add(parent, {.kind = UiKind::Text,
                            .id = std::move(id),
                            .style = {.padding = 3},
                            .height = 24,
                            .text = std::move(title),
                            .textStyle = {color, 12},
                            .maxLines = 1});
    };
    const auto button = [&](UiNodeId parent, std::string id, std::string title, float width = 0) {
        return add(parent, {.kind = UiKind::Button,
                            .id = std::move(id),
                            .width = width,
                            .height = 24,
                            .text = std::move(title),
                            .textStyle = {kText, 12},
                            .maxLines = 1,
                            .paint = {.fill = 0x2C2C2CFFU, .accent = kAccent, .radius = 3}});
    };
    const auto root = add({}, {.id = "root"});
    const auto bar =
        add(root, {.id = "bar",
                   .style = {.padding = 6, .gap = 12, .direction = ui::UiDirection::Row},
                   .height = 36,
                   .paint = {.fill = kHeader}});
    text(bar, "brand", "KAGAMI", kAccent);
    button(bar, "view", "View", 72);
    text(bar, "mode", "Scene preview", kMuted);
    const auto left = add(
        root, {.id = "outliner", .style = {.padding = 10, .gap = 5}, .paint = {.fill = kPanel}});
    text(left, "caption", std::format("OUTLINER    {}", scene.size()), 0xEDEDEDFFU);
    text(left, "hint", "Filter by name", kMuted);
    add(left,
        {.kind = UiKind::TextField,
         .id = "filter",
         .style = {.padding = 5},
         .height = 30,
         .textStyle = {kText, 12},
         .paint = {.fill = 0x181818FFU, .border = 0x444444FFU, .accent = kAccent, .radius = 3}});
    const auto rows =
        add(left, {.kind = UiKind::Scroll, .id = "rows", .style = {.gap = 2, .grow = 1}});
    for (const auto entity : scene.entities()) {
        button(rows, rowId(entity), label(scene, entity));
    }
    text(rows, "empty", "No matching entities", kMuted);
    tree_.setShown(tree_.find("empty"), scene.size() == 0);
    const auto right = add(root, {.kind = UiKind::Scroll,
                                  .id = "inspector",
                                  .style = {.padding = 12, .gap = 4},
                                  .paint = {.fill = kPanel}});
    text(right, "heading", "INSPECTOR", 0xEDEDEDFFU);
    text(right, "selection", "No selection", kAccent);
    text(right, "kind", "");
    text(right, "position", "Position   /   m", kMuted);
    text(right, "x", "", 0xE5736DFFU);
    text(right, "y", "", 0x86C566FFU);
    text(right, "z", "", 0x719DF2FFU);
    text(right, "ev", "EV100 offset      +0.00", kMuted);
    add(right, {.kind = UiKind::Slider,
                .id = "exposure",
                .height = 24,
                .paint = {.fill = 0x444444FFU, .accent = kAccent},
                .value = 0.5F});
    button(right, "reset", "Reset exposure");
    const auto menu =
        add(root, {.id = "menu",
                   .style = {.padding = 6, .gap = 3, .absolute = ui::UiRect{65, 36, 170, 63}},
                   .paint = {.fill = kHeader, .border = 0x484848FFU, .radius = 4, .borderWidth = 1},
                   .shown = false});
    button(menu, "toggle", "Hide inspector");
    button(menu, "clear", "Clear filter");
    if (scene.size() != 0) {
        select(*scene.entities().begin());
    }
}

void Trial::select(runtime::Entity entity) {
    const auto mark = [&](runtime::Entity id, bool active) {
        tree_.setText(tree_.find(rowId(id)), (active ? "●  " : "") + label(scene_, id));
    };
    if (selected_.isValid()) {
        mark(selected_, false);
    }
    selected_ = entity;
    mark(entity, true);
    tree_.setText(tree_.find("selection"), label(scene_, entity));
    const auto* transform = scene_.get<runtime::Transform>(entity);
    const std::string_view kind = scene_.get<runtime::Light>(entity)   ? "Light"
                                  : scene_.get<runtime::Model>(entity) ? "Model"
                                                                       : "Entity";
    tree_.setText(tree_.find("kind"), std::format("{}    #{}", kind, entity.index()));
    for (const auto* id : {"position", "x", "y", "z"}) {
        tree_.setShown(tree_.find(id), transform != nullptr);
    }
    if (transform) {
        const auto p = transform->position;
        tree_.setText(tree_.find("x"), std::format("X       {:.3f}", p.x));
        tree_.setText(tree_.find("y"), std::format("Y       {:.3f}", p.y));
        tree_.setText(tree_.find("z"), std::format("Z       {:.3f}", p.z));
    }
}

void Trial::filter(std::string_view query) {
    bool any = false;
    for (const auto entity : scene_.entities()) {
        const bool match = label(scene_, entity).contains(query);
        tree_.setShown(tree_.find(rowId(entity)), match);
        any = any || match;
    }
    tree_.setShown(tree_.find("empty"), !any);
    tree_.setScroll(tree_.find("rows"), 0);
}

bool Trial::route(const platform::WindowEventPayload& event) {
    const auto hover = tree_.hovered();
    const bool used = tree_.route(event);
    dirty_ = dirty_ || used || hover != tree_.hovered() ||
             std::holds_alternative<platform::FocusEvent>(event);
    for (const auto& action : tree_.takeEvents()) {
        dirty_ = true;
        if (action.kind == ui::UiEventKind::ValueChanged) {
            if (action.id == "filter") {
                filter(std::get<std::string>(action.value));
            } else if (action.id == "exposure") {
                offset_ = (std::get<float>(action.value) - 0.5F) * 8;
                tree_.setText(tree_.find("ev"), std::format("EV100 offset      {:+.2f}", offset_));
            }
        }
        if (action.kind != ui::UiEventKind::Activate) {
            continue;
        }
        if (action.id.starts_with("row-")) {
            const auto key = std::string_view(action.id).substr(4);
            std::uint64_t packed = 0;
            const auto parsed = std::from_chars(key.data(), key.data() + key.size(), packed);
            KAGAMI_ASSERT(parsed.ec == std::errc{} && parsed.ptr == key.data() + key.size(),
                          "invalid editor row id");
            select(runtime::entityFromPacked(packed));
        } else if (action.id == "reset") {
            offset_ = 0;
            tree_.setValue(tree_.find("exposure"), 0.5F);
            tree_.setText(tree_.find("ev"), "EV100 offset      +0.00");
        } else if (action.id == "toggle") {
            inspector_ = !inspector_;
            tree_.setText(tree_.find("toggle"), inspector_ ? "Hide inspector" : "Show inspector");
            tree_.setShown(tree_.find("inspector"), inspector_);
        } else if (action.id == "clear") {
            tree_.setText(tree_.find("filter"), "");
            filter({});
        }
        menu_ = action.id == "view" && !menu_;
        tree_.setShown(tree_.find("menu"), menu_);
    }
    return used;
}

bool Trial::layout(platform::ResizeEvent viewport) {
    if (viewport.width != viewport_.width || viewport.height != viewport_.height ||
        viewport.scale != viewport_.scale) {
        viewport_ = viewport;
        const auto width = static_cast<float>(viewport.width / viewport.scale);
        const auto height = static_cast<float>(viewport.height / viewport.scale);
        const float side = std::min(224.0F, width * 0.32F);
        const float h = std::max(0.0F, height - 36);
        tree_.setStyle(tree_.find("outliner"),
                       {.padding = 10, .gap = 5, .absolute = ui::UiRect{0, 36, side, h}});
        tree_.setStyle(
            tree_.find("inspector"),
            {.padding = 12, .gap = 4, .absolute = ui::UiRect{width - side, 36, side, h}});
        dirty_ = true;
    }
    if (!std::exchange(dirty_, false)) {
        return false;
    }
    tree_.layout(viewport);
    return true;
}
} // namespace kagami::editor

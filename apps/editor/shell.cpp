// SPDX-License-Identifier: Apache-2.0
#include "shell.hpp"

#include "parse_number.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/guid.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <numbers>
#include <utility>

namespace kagami::editor {
namespace {
namespace ui = render_2d;
using ui::UiNodeId;

constexpr double kDegrees = 180.0 / std::numbers::pi;
constexpr float kStops = 4.0F; ///< The slider goes this far to both sides.

std::string rowId(runtime::Entity entity) {
    return std::format("row-{}", entity.packed());
}

std::string label(const runtime::Registry& scene, runtime::Entity entity) {
    const auto name = runtime::nameOf(scene, entity);
    return name.empty() ? std::format("Entity {}", entity.index()) : std::string(name);
}

ui::UiIcon iconOf(const runtime::Registry& scene, runtime::Entity entity) {
    if (const auto* light = scene.get<runtime::Light>(entity)) {
        switch (light->kind) {
        case runtime::LightKind::Directional:
        case runtime::LightKind::Sun:
            return icons::kSun;
        case runtime::LightKind::Spot:
            return icons::kSpot;
        case runtime::LightKind::Rect:
            return icons::kRect;
        }
    }
    return scene.get<runtime::Model>(entity) != nullptr ? icons::kModel : icons::kEntity;
}

/// Degrees about X, Y and Z of a rotation that turns about Z first, then X, then Y.
Vec3d toDegrees(const Quat& q) {
    const double x = q.x;
    const double y = q.y;
    const double z = q.z;
    const double w = q.w;
    const double sine = std::clamp(2.0 * ((w * x) - (y * z)), -1.0, 1.0);
    Vec3d out{std::asin(sine), 0.0, 0.0};
    if (std::abs(sine) > 0.99999) { // Looking straight up or down, Y and Z turn about one axis.
        out.y = std::atan2(-2.0 * ((x * z) - (w * y)), 1.0 - (2.0 * ((y * y) + (z * z))));
    } else {
        out.y = std::atan2(2.0 * ((x * z) + (w * y)), 1.0 - (2.0 * ((x * x) + (y * y))));
        out.z = std::atan2(2.0 * ((x * y) + (w * z)), 1.0 - (2.0 * ((x * x) + (z * z))));
    }
    return {out.x * kDegrees, out.y * kDegrees, out.z * kDegrees};
}

Quat fromDegrees(const Vec3d& degrees) {
    const auto turn = [](const Vec3& axis, double angle) {
        return quatFromAxisAngle(axis, static_cast<float>(angle / kDegrees));
    };
    return normalize(turn({0, 1, 0}, degrees.y) * turn({1, 0, 0}, degrees.x) *
                     turn({0, 0, 1}, degrees.z));
}
} // namespace

Shell::Shell(const runtime::Registry& scene, std::string_view title, const ui::FontLibrary& fonts,
             std::span<const ui::FontId> chain, Language language)
    : scene_(&scene), language_(language),
      tree_(fonts, chain,
            (scene.size() * 3U) + 320U + widgets::Gallery::kNodes + widgets::DataGallery::kNodes +
                widgets::DockGallery::kNodes) {
    tree_.setPointerFocusRing(false);
    tree_.addShortcut(platform::KeyCode::F4, {}, "toggle-full");
    buildStage();
    buildExposure();
    buildOutliner();
    buildInspector();
    buildBar(title);
    KAGAMI_ASSERT(fields_.size() == std::to_underlying(Field::Height) + 1U,
                  "the number fields must follow Field");
    filterRows();
    if (scene.size() != 0) {
        select(*scene.entities().begin());
    }
}

std::string Shell::say(std::string_view english, std::string_view chinese) const {
    return std::string(language_ == Language::Chinese ? chinese : english);
}

void Shell::addRow(UiNodeId parent, runtime::Entity entity) {
    Kit kit(tree_);
    const auto id = rowId(entity);
    const auto row = kit.row(parent, id);
    kit.icon(
        kit.add(row, {.id = id + "-indent",
                      .style = {.direction = ui::UiDirection::Row, .mainAlign = ui::UiAlign::End},
                      .width = 32,
                      .height = ui::kUiIconGrid}),
        id + "-icon", iconOf(*scene_, entity));
    kit.text(row, id + "-name", label(*scene_, entity));
}

void Shell::mark(runtime::Entity entity, bool selected) {
    const auto id = rowId(entity);
    tree_.setPaint(tree_.find(id), {.fill = selected ? theme::kSelected : 0U,
                                    .accent = theme::kAccent,
                                    .radius = 0.0F,
                                    .hover = selected ? theme::kSelected : theme::kRaised});
    tree_.setTextColor(tree_.find(id + "-name"), selected ? theme::kSelectedText : theme::kText);
    tree_.setTextColor(tree_.find(id + "-icon"), selected ? theme::kAccent : theme::kSecondary);
}

void Shell::select(runtime::Entity entity) {
    if (current_.entity.isValid()) {
        mark(current_.entity, false);
    }
    mark(entity, true);
    current_ = {.entity = entity};
    if (const auto* transform = scene_->get<runtime::Transform>(entity)) {
        current_.transform = *transform;
    }
    if (const auto* light = scene_->get<runtime::Light>(entity)) {
        current_.light = *light;
    }
    // Edits that the world has not taken yet.
    for (const Edit& edit : pending_) {
        if (edit.entity == entity) {
            current_.transform = edit.transform ? edit.transform : current_.transform;
            current_.light = edit.light ? edit.light : current_.light;
        }
    }
    tree_.setText(tree_.find("selection"), label(*scene_, entity));
    tree_.setText(tree_.find("kind"), std::format("id {}", entity.index()));
    tree_.setIcon(tree_.find("selection-icon"), iconOf(*scene_, entity));
    const auto* model = scene_->get<runtime::Model>(entity);
    tree_.setText(tree_.find("asset"), model != nullptr ? toString(model->asset) : "");
    tree_.setShown(tree_.find("transform-section"), current_.transform.has_value());
    tree_.setShown(tree_.find("light-section"), current_.light.has_value());
    tree_.setShown(tree_.find("model-section"), model != nullptr);
    if (current_.light) {
        const auto kind = current_.light->kind;
        const bool spot = kind == runtime::LightKind::Spot;
        const bool rect = kind == runtime::LightKind::Rect;
        std::string_view unit = spot ? "cd" : "lx";
        if (rect) {
            unit = "nits";
        }
        tree_.setText(tree_.find("intensity-row-label"),
                      std::format("{} {}", say("Strength", "强度"), unit));
        tree_.setShown(tree_.find("cone-row"), spot);
        tree_.setShown(tree_.find("size-row"), rect);
    }
    showFields();
    moved_ = true;
}

void Shell::showFields() {
    const auto set = [&](Field field, double value) {
        fields_[std::to_underlying(field)].set(value);
    };
    if (const auto& transform = current_.transform) {
        const Vec3d turned = toDegrees(transform->rotation);
        set(Field::PositionX, transform->position.x);
        set(Field::PositionY, transform->position.y);
        set(Field::PositionZ, transform->position.z);
        set(Field::RotationX, turned.x);
        set(Field::RotationY, turned.y);
        set(Field::RotationZ, turned.z);
        set(Field::ScaleX, transform->scale.x);
        set(Field::ScaleY, transform->scale.y);
        set(Field::ScaleZ, transform->scale.z);
    }
    if (const auto& light = current_.light) {
        set(Field::Intensity, light->intensity);
        set(Field::Red, light->color.x);
        set(Field::Green, light->color.y);
        set(Field::Blue, light->color.z);
        set(Field::InnerCone, light->innerCone * kDegrees);
        set(Field::OuterCone, light->outerCone * kDegrees);
        set(Field::Width, light->size.x);
        set(Field::Height, light->size.y);
    }
}

void Shell::changed(Field field) {
    const auto value = [&](Field of) { return fields_[std::to_underlying(of)].value(); };
    const double now = value(field);
    const auto narrow = static_cast<float>(now);
    if (std::ranges::find(originals_, current_.entity, &Edit::entity) == originals_.end()) {
        originals_.push_back(current_);
    }
    // Only the field that changed, since the others show rounded numbers.
    runtime::Transform transform = current_.transform.value_or(runtime::Transform{});
    runtime::Light light = current_.light.value_or(runtime::Light{});
    switch (field) {
    case Field::PositionX:
        transform.position.x = now;
        break;
    case Field::PositionY:
        transform.position.y = now;
        break;
    case Field::PositionZ:
        transform.position.z = now;
        break;
    case Field::RotationX:
    case Field::RotationY:
    case Field::RotationZ:
        transform.rotation = fromDegrees(
            {value(Field::RotationX), value(Field::RotationY), value(Field::RotationZ)});
        break;
    case Field::ScaleX:
        transform.scale.x = narrow;
        break;
    case Field::ScaleY:
        transform.scale.y = narrow;
        break;
    case Field::ScaleZ:
        transform.scale.z = narrow;
        break;
    case Field::Intensity:
        light.intensity = narrow;
        break;
    case Field::Red:
        light.color.x = narrow;
        break;
    case Field::Green:
        light.color.y = narrow;
        break;
    case Field::Blue:
        light.color.z = narrow;
        break;
    case Field::InnerCone: // The other angle makes way.
        light.innerCone = static_cast<float>(now / kDegrees);
        if (light.innerCone > light.outerCone) {
            light.outerCone = light.innerCone;
            fields_[std::to_underlying(Field::OuterCone)].set(now);
        }
        break;
    case Field::OuterCone:
        light.outerCone = static_cast<float>(now / kDegrees);
        if (light.outerCone < light.innerCone) {
            light.innerCone = light.outerCone;
            fields_[std::to_underlying(Field::InnerCone)].set(now);
        }
        break;
    case Field::Width:
        light.size.x = narrow;
        break;
    case Field::Height:
        light.size.y = narrow;
        break;
    }
    Edit edit{.entity = current_.entity};
    if (field < Field::Intensity) {
        current_.transform = edit.transform = transform;
    } else {
        current_.light = edit.light = light;
    }
    queue(edit);
}

void Shell::queue(const Edit& edit) {
    const auto it = std::ranges::find(pending_, edit.entity, &Edit::entity);
    Edit& waiting = it != pending_.end() ? *it : pending_.emplace_back(Edit{.entity = edit.entity});
    waiting.transform = edit.transform ? edit.transform : waiting.transform;
    waiting.light = edit.light ? edit.light : waiting.light;
}

void Shell::reload() {
    if (current_.entity.isValid()) {
        select(current_.entity);
    }
}

renderer::TargetRect Shell::sceneRect() const {
    const auto rect = tree_.rect(view_);
    if (!rect) {
        return {};
    }
    const auto clip = [](float at, std::uint32_t most) {
        return static_cast<std::uint32_t>(
            std::clamp(std::round(at), 0.0F, static_cast<float>(most)));
    };
    const std::uint32_t left = clip(rect->x, viewport_.width);
    const std::uint32_t top = clip(rect->y, viewport_.height);
    return {.x = left,
            .y = top,
            .extent = {.width = clip(rect->x + rect->width, viewport_.width) - left,
                       .height = clip(rect->y + rect->height, viewport_.height) - top}};
}

Result<void> Shell::setPanels(std::string_view text) {
    std::vector<std::string> ids;
    for (const widgets::DockPanel& panel : panels()) {
        ids.push_back(panel.id);
    }
    auto layout = widgets::DockLayout::parse(text, ids);
    if (!layout) {
        return std::unexpected(layout.error());
    }
    dock_.setLayout(std::move(*layout));
    moved_ = true;
    return {};
}

std::vector<runtime::Command> Shell::takeCommands() {
    std::vector<runtime::Command> commands;
    for (const Edit& edit : std::exchange(pending_, {})) {
        if (edit.transform) {
            commands.emplace_back(runtime::SetTransform{edit.entity, *edit.transform});
        }
        if (edit.light) {
            commands.emplace_back(runtime::SetLight{edit.entity, *edit.light});
        }
    }
    return commands;
}

void Shell::filterRows() {
    bool any = false;
    for (const Group& group : groups_) {
        bool found = false;
        for (const auto entity : group.entities) {
            const bool match = label(*scene_, entity).contains(filter_->text());
            // A search looks into closed groups too.
            tree_.setShown(tree_.find(rowId(entity)),
                           match && (group.open || !filter_->text().empty()));
            found = found || match;
        }
        tree_.setShown(tree_.find(group.id), found);
        tree_.setIcon(tree_.find(group.id + "-icon"),
                      group.open || !filter_->text().empty() ? icons::kOpen : icons::kClosed);
        any = any || found;
    }
    tree_.setShown(tree_.find("empty"), !any);
}

void Shell::setExposure(float offset) {
    offset_ = offset;
    tree_.setText(tree_.find("ev"), std::format("{:+.2f} EV", offset));
}

void Shell::togglePage(Page page) {
    page_ = page_ == page ? Page::None : page;
    moved_ = true;
}

bool Shell::panelShown(std::string_view panel) const {
    if (!full_) {
        return dock_.layout().isOpen(panel);
    }
    return panel == "outliner" ? fullOutliner_ : fullInspector_;
}

void Shell::togglePanel(std::string_view panel) {
    if (full_) {
        bool& shown = panel == "outliner" ? fullOutliner_ : fullInspector_;
        shown = !shown;
    } else {
        dock_.setOpen(panel, !panelShown(panel));
    }
    moved_ = true;
}

void Shell::activate(std::string_view id) {
    if (id == "view") {
        viewMenu_.openBelow(tree_.find(id));
    } else if (id == "object") {
        objectMenu_.openBelow(tree_.find(id));
    } else if (id == "full" || id == "toggle-full") {
        full_ = !full_;
        moved_ = true;
    } else if (id == "toggle-outliner") {
        togglePanel("outliner");
    } else if (id == "toggle") {
        togglePanel("inspector");
    } else if (id == "reset-panels") {
        dock_.setLayout(defaultLayout());
        moved_ = true;
    } else if (id == "toggle-gallery") {
        togglePage(Page::Components);
    } else if (id == "toggle-data") {
        togglePage(Page::Data);
    } else if (id == "toggle-docking") {
        togglePage(Page::Docking);
    } else if (id == "reset") {
        setExposure(0);
        tree_.setValue(tree_.find("exposure"), 0.5F);
    } else if (id == "revert" || id == "revert-all") {
        std::erase_if(originals_, [&](const Edit& original) {
            const bool chosen = id == "revert-all" || original.entity == current_.entity;
            if (chosen) {
                queue(original);
            }
            return chosen;
        });
        reload();
    } else if (id.starts_with("row-")) {
        const auto key = id.substr(4);
        const auto packed = app::parseNumber<std::uint64_t>(key);
        KAGAMI_ASSERT(packed.has_value(), "invalid editor row id");
        select(runtime::entityFromPacked(*packed));
    } else if (const auto group = std::ranges::find(groups_, id, &Group::id);
               group != groups_.end()) {
        group->open = !group->open;
        filterRows();
    } else if (const auto section = std::ranges::find(sections_, id, &Section::id);
               section != sections_.end()) {
        section->open = !section->open;
        tree_.setShown(tree_.find(section->id + "-body"), section->open);
        tree_.setIcon(tree_.find(section->id + "-icon"),
                      section->open ? icons::kOpen : icons::kClosed);
        moved_ = true;
    }
}

bool Shell::overPanel() const {
    const UiNodeId hovered = tree_.hovered();
    return hovered.isValid() && hovered != root_ && hovered != stage_ && hovered != view_ &&
           !dock_.overCenter();
}

bool Shell::route(const platform::WindowEventPayload& event) {
    bool used = tree_.route(event);
    // Buttons and the wheel do not reach the camera through a panel; releases do, for a look that
    // started over the scene.
    const auto* button = std::get_if<platform::MouseButtonEvent>(&event);
    used = used || (((button != nullptr && button->pressed) ||
                     std::holds_alternative<platform::ScrollEvent>(event)) &&
                    overPanel());
    const auto* key = std::get_if<platform::KeyEvent>(&event);
    if (!used && key != nullptr && key->pressed && key->key == platform::KeyCode::Escape) {
        used = std::ranges::any_of(fields_, [](NumberField& field) { return field.cancel(); });
    }
    dirty_ = dirty_ || used || std::holds_alternative<platform::FocusEvent>(event);
    for (const auto& action : tree_.takeEvents()) {
        dirty_ = true;
        if (dock_.handle(action)) {
            moved_ = true;
            continue;
        }
        for (std::size_t i = 0; i < fields_.size(); ++i) {
            if (fields_[i].handle(action)) {
                changed(static_cast<Field>(i));
            }
        }
        gallery_->handle(action);
        data_->handle(action);
        docking_->handle(action);
        auto chosen = viewMenu_.handle(action);
        chosen = chosen ? chosen : objectMenu_.handle(action);
        if (chosen) {
            activate(*chosen);
        } else if (action.kind == ui::UiEventKind::Activate) {
            activate(action.id);
        }
        if (filter_->handle(action)) {
            filterRows();
            tree_.setScroll(tree_.find("rows"), 0);
        } else if (action.kind == ui::UiEventKind::ValueChanged && action.id == "exposure") {
            setExposure((std::get<float>(action.value) - 0.5F) * 2.0F * kStops);
        }
    }
    return used;
}

bool Shell::layout(platform::ResizeEvent viewport, float seconds) {
    if (viewport.width != viewport_.width || viewport.height != viewport_.height ||
        viewport.scale != viewport_.scale) {
        viewport_ = viewport;
        moved_ = true;
    }
    dirty_ = toasts_.update(seconds) || dirty_;
    dirty_ = hints_.update(seconds) || dirty_;
    dirty_ = viewMenu_.update(seconds) || dirty_;
    dirty_ = gallery_->update(seconds) || dirty_;
    dirty_ = data_->update() || dirty_;
    dirty_ = docking_->update(viewport.scale) || dirty_;
    dock_.setDocked(!full_);
    dirty_ = dock_.update(dockArea()) || dirty_;
    const bool moving = tree_.advance(seconds);
    if (std::exchange(moved_, false)) {
        dirty_ = false;
        place();
        return true;
    }
    if (std::exchange(dirty_, false)) {
        tree_.layout(viewport);
        return true;
    }
    return moving;
}
} // namespace kagami::editor

// SPDX-License-Identifier: Apache-2.0
#include "viewport.hpp"

#include "labels.hpp"
#include "prefab_edits.hpp"
#include "theme.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <ranges>

namespace kagami::editor {
namespace {

namespace theme = widgets::theme;
using platform::KeyCode;
using runtime::Entity;
using runtime::Transform;

constexpr float kIcon = 20.0F; ///< Logical pixels.
constexpr float kClick = 4.0F; ///< A press that moves farther is no click.

[[nodiscard]] Vec3d turned(const Quat& rotation, const Vec3d& offset) {
    const Vec3 result =
        rotate(rotation, Vec3{static_cast<float>(offset.x), static_cast<float>(offset.y),
                              static_cast<float>(offset.z)});
    return {result.x, result.y, result.z};
}

/// Where a drag brings something that was at `start`.
[[nodiscard]] Transform dragged(const Transform& start, const DragDelta& delta,
                                const Vec3d& pivot) {
    Transform place = start;
    place.position = pivot + turned(delta.rotation, start.position - pivot) + delta.translation;
    if (delta.rotation == Quat{}) { // Not through the rounding of a rotation.
        place.position = start.position + delta.translation;
    } else {
        place.rotation = normalize(delta.rotation * start.rotation);
    }
    place.scale = {start.scale.x * delta.scale.x, start.scale.y * delta.scale.y,
                   start.scale.z * delta.scale.z};
    return place;
}

[[nodiscard]] bool isControl(KeyCode key) {
    return key == KeyCode::LeftControl || key == KeyCode::RightControl;
}
[[nodiscard]] bool isShift(KeyCode key) {
    return key == KeyCode::LeftShift || key == KeyCode::RightShift;
}

} // namespace

void drawIcon(render_2d::QuadBatcher& batch, render_2d::UiIcon icon, float x, float y, float size,
              std::uint32_t color) {
    const float unit = size / render_2d::kUiIconGrid;
    const float width = std::max(1.0F, 1.2F * unit);
    for (const render_2d::UiIconPart& part : icon) {
        const render_2d::UiRect rect{x + (part.rect.x * unit), y + (part.rect.y * unit),
                                     part.rect.width * unit, part.rect.height * unit};
        switch (part.shape) {
        case render_2d::UiIconPart::Shape::Line:
            batch.line(rect.x, rect.y, rect.x + rect.width, rect.y + rect.height, width, color);
            break;
        case render_2d::UiIconPart::Shape::Frame:
            batch.rounded(rect, part.radius * unit, color, width);
            break;
        case render_2d::UiIconPart::Shape::Fill:
            batch.rounded(rect, part.radius * unit, color);
            break;
        }
    }
}

void Viewport::setScene(const runtime::Registry& scene, const SceneDocument* document) {
    scene_ = &scene;
    document_ = document;
    gizmo_.endDrag();
    pressed_.reset();
    hovered_ = GizmoAxis::None;
    worldLines_.clear();
    changed_ = true;
}

void Viewport::setBoxes(ModelBoxes models, ModelBoxes colliders) {
    models_ = std::move(models);
    colliders_ = std::move(colliders);
}

ViewProjection Viewport::projection() const {
    const auto scale = static_cast<float>(frame_.scale);
    return {.cameraPos = frame_.camera.position,
            .cameraRot = frame_.camera.rotation,
            .width = static_cast<float>(frame_.rect.extent.width) / scale,
            .height = static_cast<float>(frame_.rect.extent.height) / scale,
            .verticalFov = frame_.camera.verticalFov,
            .nearPlane = frame_.camera.nearPlane,
            .orthographicHeight = frame_.camera.orthographicHeight};
}

Vec2 Viewport::local(double x, double y) const {
    return {static_cast<float>((x - frame_.rect.x) / frame_.scale),
            static_cast<float>((y - frame_.rect.y) / frame_.scale)};
}

std::optional<std::array<std::uint32_t, 2>> Viewport::pixel() const {
    const double x = static_cast<double>(pointer_.x) * frame_.scale;
    const double y = static_cast<double>(pointer_.y) * frame_.scale;
    if (x < 0 || y < 0 || x >= frame_.rect.extent.width || y >= frame_.rect.extent.height) {
        return std::nullopt;
    }
    return std::array{static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)};
}

std::optional<Transform> Viewport::pivot(std::span<const Entity> selection) const {
    if (document_ == nullptr || selection.empty()) {
        return std::nullopt;
    }
    const auto member = document_->memberOf(selection.back());
    const auto whole = [&] {
        return std::ranges::all_of(document_->entitiesOf(member->instance), [&](Entity entity) {
            return std::ranges::contains(selection, entity);
        });
    };
    if (member && whole()) {
        const auto& prefabs = document_->metadata().prefabs;
        const auto instance =
            std::ranges::find(prefabs, member->instance, &runtime::PrefabInstance::id);
        return Transform{.position = instance->position,
                         .rotation = instance->rotation,
                         .scale = instance->scale};
    }
    const auto* place = scene_->get<Transform>(selection.back());
    return place != nullptr ? std::optional(*place) : std::nullopt;
}

void Viewport::start(std::span<const Entity> selection) {
    entities_.clear();
    instances_.clear();
    moved_ = false;
    ++group_;
    for (const runtime::PrefabInstance& instance : document_->metadata().prefabs) {
        const auto parts = document_->entitiesOf(instance.id);
        if (!parts.empty() && std::ranges::all_of(parts, [&](Entity entity) {
                return std::ranges::contains(selection, entity);
            })) {
            instances_.push_back({.instance = instance.id,
                                  .place = {.position = instance.position,
                                            .rotation = instance.rotation,
                                            .scale = instance.scale}});
        }
    }
    for (const Entity entity : selection) {
        const auto member = document_->memberOf(entity);
        const auto* place = scene_->get<Transform>(entity);
        if (place != nullptr && (!member || !std::ranges::contains(instances_, member->instance,
                                                                   &Placement::instance))) {
            entities_.push_back({.entity = entity, .place = *place});
        }
    }
}

void Viewport::move(const std::string& name) {
    const SnapSettings snap{.enabled = settings_.snap != control_};
    const DragDelta delta = gizmo_.updateDrag(projection(), pointer_, snap);
    // Of the steps since the last frame only the newest counts: each starts at the beginning.
    actions_.clear();
    const EditInfo info{.name = name, .group = group_};
    if (!entities_.empty()) {
        SceneEdit edit{.info = info, .edit = {}};
        for (const Started& started : entities_) {
            const Transform place = dragged(started.place, delta, pivot_);
            const auto bytes = std::as_bytes(std::span(&place, 1));
            edit.edit.components.push_back({.entity = started.entity,
                                            .component = runtime::kComponentId<Transform>,
                                            .value = {bytes.begin(), bytes.end()}});
        }
        actions_.emplace_back(std::move(edit));
    }
    if (!instances_.empty()) {
        std::vector<Placement> places = instances_;
        for (Placement& instance : places) {
            instance.place = dragged(instance.place, delta, pivot_);
        }
        actions_.emplace_back(TextEdit{
            .info = info, .change = [places = std::move(places)](std::string scene) {
                Result<std::string> text = std::move(scene);
                for (const auto& [id, to] : places) {
                    text = text.and_then([&](const std::string& now) {
                        return placePrefabInstance(now, id, to.position, to.rotation, to.scale);
                    });
                }
                return text;
            }});
    }
    moved_ = true;
    changed_ = true;
}

bool Viewport::hasIcon(Entity entity) const {
    return scene_->get<Transform>(entity) != nullptr &&
           scene_->get<runtime::Model>(entity) == nullptr;
}

std::optional<Entity> Viewport::iconAt(Vec2 at) const {
    if (!settings_.helpers) {
        return std::nullopt;
    }
    const ViewProjection view = projection();
    std::optional<Entity> nearest;
    double best = std::numeric_limits<double>::max();
    for (const Entity entity : scene_->entities()) {
        if (!hasIcon(entity)) {
            continue;
        }
        const Vec3d place = scene_->get<Transform>(entity)->position;
        const auto center = view.project(place);
        const Vec3d away = place - view.cameraPos;
        const double distance = std::hypot(away.x, away.y, away.z);
        if (center && std::abs(center->x - at.x) <= kIcon / 2 &&
            std::abs(center->y - at.y) <= kIcon / 2 && distance < best) {
            best = distance;
            nearest = entity;
        }
    }
    return nearest;
}

void Viewport::hover(std::span<const Entity> selection, bool over) {
    GizmoAxis now = GizmoAxis::None;
    if (const auto at = over ? pivot(selection) : std::nullopt) {
        gizmo_.setMode(settings_.tool);
        gizmo_.setSpace(settings_.local ? GizmoSpace::Local : GizmoSpace::World);
        now = gizmo_.hitTest(projection(), at->position, at->rotation, pointer_);
    }
    changed_ = std::exchange(hovered_, now) != now || changed_;
}

bool Viewport::press(std::span<const Entity> selection) {
    hover(selection, true);
    const auto at = pivot(selection);
    if (hovered_ == GizmoAxis::None || !at) {
        pressed_ = pointer_;
        return true;
    }
    pivot_ = at->position;
    start(selection);
    gizmo_.beginDrag(projection(), hovered_, at->position, at->rotation, at->scale, pointer_);
    return true;
}

bool Viewport::release() {
    if (gizmo_.dragging()) {
        gizmo_.endDrag();
        changed_ = true;
        return true;
    }
    const auto from = std::exchange(pressed_, std::nullopt);
    if (!from) {
        return false;
    }
    const auto at = pixel();
    if (at && std::hypot(from->x - pointer_.x, from->y - pointer_.y) <= kClick) {
        if (const auto icon = iconAt(pointer_)) {
            iconHit_ = IconHit{.entity = *icon, .extend = shift_ || control_};
        } else {
            actions_.emplace_back(Pick{.pixel = *at, .extend = shift_ || control_});
        }
    }
    return true;
}

bool Viewport::route(const platform::WindowEventPayload& event, std::span<const Entity> selection,
                     bool over, const std::string& name) {
    if (const auto* key = std::get_if<platform::KeyEvent>(&event)) {
        if (isControl(key->key)) {
            control_ = key->pressed;
        } else if (isShift(key->key)) {
            shift_ = key->pressed;
        } else if (key->pressed && key->key == KeyCode::Escape && gizmo_.dragging()) {
            gizmo_.endDrag();
            actions_.clear();
            if (moved_) {
                actions_.emplace_back(CancelDrag{group_});
            }
            changed_ = true;
            return true;
        }
        return false;
    }
    if (const auto* focus = std::get_if<platform::FocusEvent>(&event);
        focus != nullptr && !focus->focused) {
        control_ = shift_ = false; // Releases arrive at the other window.
        pressed_.reset();
        if (gizmo_.dragging()) {
            gizmo_.endDrag();
            changed_ = true;
        }
        return false;
    }
    if (const auto* to = std::get_if<platform::MouseMoveEvent>(&event)) {
        pointer_ = local(to->x, to->y);
        if (gizmo_.dragging()) {
            move(name);
            return true;
        }
        if (!pressed_) {
            hover(selection, over);
        }
        return false;
    }
    const auto* button = std::get_if<platform::MouseButtonEvent>(&event);
    if (button == nullptr || button->button != platform::MouseButton::Left) {
        return false;
    }
    return button->pressed ? over && press(selection) : release();
}

void Viewport::drawLine(render_2d::QuadBatcher& batch, Vec2 a, Vec2 b, float width,
                        std::uint32_t color) const {
    const auto scale = static_cast<float>(frame_.scale);
    const auto x = static_cast<float>(frame_.rect.x);
    const auto y = static_cast<float>(frame_.rect.y);
    batch.line(x + (a.x * scale), y + (a.y * scale), x + (b.x * scale), y + (b.y * scale),
               width * scale, color);
}

void Viewport::drawLines(render_2d::QuadBatcher& batch, const ViewProjection& view,
                         std::span<const Entity> selection) const {
    std::vector<WorldLine> lines;
    if (settings_.grid) {
        addGrid(lines, view);
    }
    std::ranges::copy(worldLines_, std::back_inserter(lines));
    if (settings_.colliders) {
        for (const Entity entity : scene_->entities()) {
            addCollider(lines, *scene_, entity, colliders_);
        }
    }
    for (const Entity entity : selection) {
        addBounds(lines, *scene_, entity, models_, theme::kAccent);
        if (settings_.helpers) {
            addShape(lines, *scene_, entity);
            addLightPath(lines, *scene_, entity);
        }
    }
    for (const WorldLine& each : lines) {
        if (const auto at = projectLine(view, each.a, each.b)) {
            drawLine(batch, at->first, at->second, 1.25F, each.color);
        }
    }
}

void Viewport::drawIcons(render_2d::QuadBatcher& batch, const ViewProjection& view,
                         std::span<const Entity> selection) const {
    const auto scale = static_cast<float>(frame_.scale);
    const float size = kIcon * scale;
    for (const Entity entity : scene_->entities()) {
        const auto at =
            hasIcon(entity) ? view.project(scene_->get<Transform>(entity)->position) : std::nullopt;
        if (!at) {
            continue;
        }
        const float x = static_cast<float>(frame_.rect.x) + (at->x * scale) - (size / 2);
        const float y = static_cast<float>(frame_.rect.y) + (at->y * scale) - (size / 2);
        const bool on = std::ranges::contains(selection, entity);
        constexpr std::uint32_t kGround = 0x1C1C1CB0U;
        batch.rounded({x, y, size, size}, size / 4, on ? theme::kAccent : kGround);
        drawIcon(batch, iconOf(*scene_, entity), x + (size * 0.15F), y + (size * 0.15F),
                 size * 0.7F, on ? theme::kOnAccent : theme::kPrimary);
    }
}

void Viewport::drawTool(render_2d::QuadBatcher& batch, const ViewProjection& view,
                        std::span<const Entity> selection) const {
    const auto at = pivot(selection);
    if (!at) {
        return;
    }
    GizmoController gizmo;
    gizmo.setMode(settings_.tool);
    gizmo.setSpace(settings_.local ? GizmoSpace::Local : GizmoSpace::World);
    for (const GizmoSegment& each :
         gizmo.buildGeometry(view, at->position, at->rotation, hovered_, gizmo_.activeAxis())) {
        drawLine(batch, each.a, each.b, each.width, each.color);
    }
}

void Viewport::draw(render_2d::QuadBatcher& batch, std::span<const Entity> selection) const {
    const render_2d::UiRect rect{static_cast<float>(frame_.rect.x),
                                 static_cast<float>(frame_.rect.y),
                                 static_cast<float>(frame_.rect.extent.width),
                                 static_cast<float>(frame_.rect.extent.height)};
    if (rect.width < 1.0F || rect.height < 1.0F) {
        return;
    }
    batch.setClip(rect);
    const ViewProjection view = projection();
    drawLines(batch, view, selection);
    if (settings_.helpers && !running_) {
        drawIcons(batch, view, selection);
    }
    if (!running_) {
        drawTool(batch, view, selection);
    }
    batch.setClip(std::nullopt);
}

} // namespace kagami::editor

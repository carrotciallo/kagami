// SPDX-License-Identifier: Apache-2.0
#pragma once

// The part of the window that shows the scene (RFC 0006 §3.4): what the pointer does there, and
// the lines over the image.

#include "actions.hpp"
#include "gizmo.hpp"
#include "scene_document.hpp"
#include "view_lines.hpp"

#include <kagami/platform/input.hpp>
#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/components.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace kagami::editor {

struct ViewSettings {
    enum class Look : std::uint8_t {
        Lit,
        Solid,       ///< A fixed light at the camera; no rays (RFC 0006 §3.8).
        SolidEntity, ///< The same, with a color for each entity.
        FalseColor   ///< Of the luminance.
    } look = Look::Lit;
    GizmoMode tool = GizmoMode::Move;
    bool local = false; ///< The axes of the selection in place of those of the world.
    bool snap = false;
    bool grid = false;
    bool helpers = true;    ///< Icons, and the shapes of the selected lights and volumes.
    bool colliders = false; ///< Of all entities.
    bool navigation = false;
    bool compare = false; ///< With the reference path tracer, right of `split`.
    float split = 0.5F;   ///< Part of the width of the scene.
    bool operator==(const ViewSettings&) const = default;
};

class Viewport {
public:
    /// The last picture of the scene.
    struct Frame {
        renderer::TargetRect rect;
        double scale = 1.0;
        renderer::CameraDesc camera;
        bool operator==(const Frame&) const = default;
    };
    /// An entity whose icon the user clicked.
    struct IconHit {
        runtime::Entity entity;
        bool extend = false;
    };

    explicit Viewport(const runtime::Registry& scene) : scene_(&scene) {}

    /// Another scene; without a document nothing can be moved.
    void setScene(const runtime::Registry& scene, const SceneDocument* document);
    void setBoxes(ModelBoxes models, ModelBoxes colliders);
    /// What the world itself knows, in place of the lines before: navigation mesh and contacts.
    void setWorldLines(std::vector<WorldLine> lines) { worldLines_ = std::move(lines); }
    /// The game has the pointer: the icons and the tool go, and the lines stay.
    void setRunning(bool running) { running_ = running; }
    /// True if the lines need a new picture.
    bool setFrame(const Frame& frame) { return std::exchange(frame_, frame) != frame; }

    [[nodiscard]] ViewSettings& settings() { return settings_; }
    [[nodiscard]] const ViewSettings& settings() const { return settings_; }

    /// `over`: the pointer is over the scene and not over a panel. True if the event was for the
    /// viewport. `name` is that of the edits.
    bool route(const platform::WindowEventPayload& event,
               std::span<const runtime::Entity> selection, bool over, const std::string& name);
    [[nodiscard]] std::vector<Action> takeActions() { return std::exchange(actions_, {}); }
    [[nodiscard]] std::optional<IconHit> takeIconHit() { return std::exchange(iconHit_, {}); }
    /// Since the last call: the pointer is over another handle or something moved.
    [[nodiscard]] bool takeChanged() { return std::exchange(changed_, false); }
    [[nodiscard]] bool dragging() const { return gizmo_.dragging(); }
    /// The pixel of the scene under the pointer; none beside it.
    [[nodiscard]] std::optional<std::array<std::uint32_t, 2>> pixel() const;

    void draw(render_2d::QuadBatcher& batch, std::span<const runtime::Entity> selection) const;

    /// What the tool holds on to: the place of the last selected entity, or of its instance.
    [[nodiscard]] std::optional<runtime::Transform>
    pivot(std::span<const runtime::Entity> selection) const;
    [[nodiscard]] std::optional<Sphere> sphereOf(std::span<const runtime::Entity> selection) const {
        return sphereAround(*scene_, selection, models_);
    }

private:
    /// A prefab instance and its place.
    struct Placement {
        std::uint64_t instance = 0;
        runtime::Transform place;
    };
    struct Started {
        runtime::Entity entity;
        runtime::Transform place;
    };
    [[nodiscard]] ViewProjection projection() const;
    [[nodiscard]] Vec2 local(double x, double y) const;
    /// Splits the selection into whole instances and entities.
    void start(std::span<const runtime::Entity> selection);
    void move(const std::string& name);
    [[nodiscard]] std::optional<runtime::Entity> iconAt(Vec2 at) const;
    [[nodiscard]] bool hasIcon(runtime::Entity entity) const;
    bool press(std::span<const runtime::Entity> selection);
    bool release();
    /// In the space of the window, in the order in which they cover each other.
    void drawLines(render_2d::QuadBatcher& batch, const ViewProjection& view,
                   std::span<const runtime::Entity> selection) const;
    void drawIcons(render_2d::QuadBatcher& batch, const ViewProjection& view,
                   std::span<const runtime::Entity> selection) const;
    void drawTool(render_2d::QuadBatcher& batch, const ViewProjection& view,
                  std::span<const runtime::Entity> selection) const;
    void drawLine(render_2d::QuadBatcher& batch, Vec2 a, Vec2 b, float width,
                  std::uint32_t color) const;
    void hover(std::span<const runtime::Entity> selection, bool over);

    const runtime::Registry* scene_;
    const SceneDocument* document_ = nullptr;
    ModelBoxes models_;
    ModelBoxes colliders_;
    std::vector<WorldLine> worldLines_;
    ViewSettings settings_;
    Frame frame_;
    GizmoController gizmo_;
    GizmoAxis hovered_ = GizmoAxis::None;
    std::vector<Action> actions_;
    std::optional<IconHit> iconHit_;
    std::vector<Started> entities_; ///< Of the drag, as they were before.
    std::vector<Placement> instances_;
    Vec3d pivot_;
    std::uint64_t group_ = std::uint64_t{1} << 32U; ///< Of a drag; not one of the inspector's.
    bool moved_ = false;                            ///< The drag has changed something.
    Vec2 pointer_{};
    std::optional<Vec2> pressed_; ///< Where the click began.
    bool control_ = false;
    bool shift_ = false;
    bool changed_ = false;
    bool running_ = false;
};

/// Draws an icon in a square of `size` pixels.
void drawIcon(render_2d::QuadBatcher& batch, render_2d::UiIcon icon, float x, float y, float size,
              std::uint32_t color);

} // namespace kagami::editor

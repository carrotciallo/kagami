// SPDX-License-Identifier: Apache-2.0
#pragma once

// 3D viewport gizmo math and snapping (RFC 0006 §4 ED1, §8). Operates in double-precision world
// coordinates and supports both perspective and orthographic views.

#include <kagami/core/math.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace kagami::editor {

enum class GizmoMode : std::uint8_t { Move, Rotate, Scale };
enum class GizmoSpace : std::uint8_t { World, Local };
enum class GizmoAxis : std::uint8_t { None, X, Y, Z, XY, XZ, YZ, Uniform };

struct SnapSettings {
    bool enabled = false;
    double moveStep = 0.25;
    float rotateDegrees = 15.0F;
    float scaleStep = 0.1F;
};

struct Ray3d {
    Vec3d origin{};
    Vec3d dir{0.0, 0.0, -1.0};
};

struct ViewProjection {
    Vec3d cameraPos{};
    Quat cameraRot{0.0F, 0.0F, 0.0F, 1.0F};
    float width = 1280.0F;
    float height = 720.0F;
    float verticalFov = 0.78539816F; ///< Radians; used when `orthographicHeight <= 0`.
    float nearPlane = 0.05F;
    float orthographicHeight = 0.0F; ///< Meters; > 0 selects orthographic projection.

    [[nodiscard]] bool isOrthographic() const noexcept { return orthographicHeight > 0.0F; }
    /// Projects a world-space point into viewport pixel coordinates (top-left origin).
    [[nodiscard]] std::optional<Vec2> project(const Vec3d& world) const noexcept;
    /// Unprojects a viewport pixel coordinate into a world-space ray.
    [[nodiscard]] Ray3d screenRay(Vec2 px) const noexcept;
    /// World-space length matching `targetPixels` screen pixels at `pivot`.
    [[nodiscard]] double worldScaleAt(const Vec3d& pivot,
                                      float targetPixels = 90.0F) const noexcept;
};

struct DragDelta {
    Vec3d translation{};
    Quat rotation{0.0F, 0.0F, 0.0F, 1.0F};
    Vec3 scale{1.0F, 1.0F, 1.0F};
};

struct GizmoSegment {
    Vec2 a{};
    Vec2 b{};
    std::uint32_t color = 0xFFFFFFFFU;
    float width = 2.0F;
    bool active = false;
};

class GizmoController {
public:
    void setMode(GizmoMode mode) noexcept { mode_ = mode; }
    [[nodiscard]] GizmoMode mode() const noexcept { return mode_; }

    void setSpace(GizmoSpace space) noexcept { space_ = space; }
    [[nodiscard]] GizmoSpace space() const noexcept { return space_; }

    [[nodiscard]] bool dragging() const noexcept { return dragging_; }
    [[nodiscard]] GizmoAxis activeAxis() const noexcept { return activeAxis_; }

    [[nodiscard]] GizmoAxis hitTest(const ViewProjection& view, const Vec3d& pivot,
                                    const Quat& orientation, Vec2 pointerPx) const noexcept;

    void beginDrag(const ViewProjection& view, GizmoAxis axis, const Vec3d& pivot,
                   const Quat& orientation, const Vec3& scale, Vec2 pointerPx) noexcept;

    [[nodiscard]] DragDelta updateDrag(const ViewProjection& view, Vec2 pointerPx,
                                       const SnapSettings& snap) const noexcept;

    void endDrag() noexcept;

    /// Builds screen-space line segments for the gizmo so the overlay can draw them directly.
    [[nodiscard]] std::vector<GizmoSegment>
    buildGeometry(const ViewProjection& view, const Vec3d& pivot, const Quat& orientation,
                  GizmoAxis hovered, GizmoAxis active) const;

private:
    [[nodiscard]] std::array<Vec3d, 3> basisAxes(const Quat& orientation) const noexcept;

    GizmoMode mode_ = GizmoMode::Move;
    GizmoSpace space_ = GizmoSpace::World;
    bool dragging_ = false;
    GizmoAxis activeAxis_ = GizmoAxis::None;
    Vec3d pivot_{};
    Quat orientation_{0.0F, 0.0F, 0.0F, 1.0F};
    Vec3 startScale_{1.0F, 1.0F, 1.0F};
    std::array<Vec3d, 3> dragAxes_{{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
    double startAxisParam_ = 0.0;
    Vec3d startPlaneHit_{};
    bool hasStartPlaneHit_ = false;
    Vec2 startPointerPx_{};
    double gizmoScale_ = 1.0;
};

} // namespace kagami::editor

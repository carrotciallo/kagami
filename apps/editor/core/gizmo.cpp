// SPDX-License-Identifier: Apache-2.0
#include "gizmo.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <utility>

namespace kagami::editor {
namespace {

constexpr std::uint32_t kAxisXColor = 0xE5736DFFU;
constexpr std::uint32_t kAxisYColor = 0x86C566FFU;
constexpr std::uint32_t kAxisZColor = 0x719DF2FFU;
constexpr std::uint32_t kAccentColor = 0xF0AD45FFU;
constexpr std::uint32_t kUniformColor = 0xEDEDEDFFU;

constexpr float kHitThresholdPx = 10.0F;
constexpr float kUniformHitPx = 12.0F;
constexpr double kPlaneMin = 0.22;
constexpr double kPlaneMax = 0.42;
constexpr std::size_t kRingSegments = 48;
constexpr double kEps = 1e-6;

[[nodiscard]] constexpr Vec3d toVec3d(const Vec3& v) noexcept {
    return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)};
}

[[nodiscard]] constexpr Vec3 toVec3(const Vec3d& v) noexcept {
    return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)};
}

[[nodiscard]] constexpr Vec3d scaleVec(const Vec3d& v, double s) noexcept {
    return {v.x * s, v.y * s, v.z * s};
}

[[nodiscard]] constexpr double dotD(const Vec3d& a, const Vec3d& b) noexcept {
    return (a.x * b.x) + (a.y * b.y) + (a.z * b.z);
}

[[nodiscard]] constexpr Vec3d crossD(const Vec3d& a, const Vec3d& b) noexcept {
    return {(a.y * b.z) - (a.z * b.y), (a.z * b.x) - (a.x * b.z), (a.x * b.y) - (a.y * b.x)};
}

[[nodiscard]] double lengthD(const Vec3d& v) noexcept {
    return std::sqrt(dotD(v, v));
}

[[nodiscard]] Vec3d normalizeD(const Vec3d& v) noexcept {
    const double len = lengthD(v);
    if (len <= kEps) {
        return {0.0, 0.0, -1.0};
    }
    return scaleVec(v, 1.0 / len);
}

struct CameraBasis {
    Vec3d right;
    Vec3d up;
    Vec3d forward;
};

[[nodiscard]] CameraBasis cameraBasisOf(const Quat& rot) noexcept {
    const Quat q = normalize(rot);
    return {.right = toVec3d(rotate(q, {1.0F, 0.0F, 0.0F})),
            .up = toVec3d(rotate(q, {0.0F, 1.0F, 0.0F})),
            .forward = toVec3d(rotate(q, {0.0F, 0.0F, -1.0F}))};
}

[[nodiscard]] float distPointToSegment(Vec2 p, Vec2 a, Vec2 b) noexcept {
    const float abx = b.x - a.x;
    const float aby = b.y - a.y;
    const float lenSq = (abx * abx) + (aby * aby);
    float t = 0.0F;
    if (lenSq > 1e-8F) {
        t = std::clamp((((p.x - a.x) * abx) + ((p.y - a.y) * aby)) / lenSq, 0.0F, 1.0F);
    }
    const float dx = p.x - (a.x + (abx * t));
    const float dy = p.y - (a.y + (aby * t));
    return std::sqrt((dx * dx) + (dy * dy));
}

[[nodiscard]] float dist2D(Vec2 a, Vec2 b) noexcept {
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    return std::sqrt((dx * dx) + (dy * dy));
}

[[nodiscard]] bool pointInQuad(Vec2 p, const std::array<Vec2, 4>& q) noexcept {
    bool pos = false;
    bool neg = false;
    for (std::size_t i = 0; i < 4; ++i) {
        const Vec2& a = q[i];
        const Vec2& b = q[(i + 1) % 4];
        const float cross = ((b.x - a.x) * (p.y - a.y)) - ((b.y - a.y) * (p.x - a.x));
        if (cross > 0.0F) {
            pos = true;
        } else if (cross < 0.0F) {
            neg = true;
        }
    }
    return !(pos && neg);
}

/// Closest parameter `t` along `pivot + axisDir * t` to `ray`.
[[nodiscard]] double closestAxisParam(const Vec3d& pivot, const Vec3d& axisDir,
                                      const Ray3d& ray) noexcept {
    const Vec3d w0 = pivot - ray.origin;
    const double b = dotD(axisDir, ray.dir);
    const double denom = 1.0 - (b * b);
    if (std::abs(denom) <= kEps) {
        return 0.0;
    }
    const double d = dotD(axisDir, w0);
    const double e = dotD(ray.dir, w0);
    return ((b * e) - d) / denom;
}

[[nodiscard]] std::optional<Vec3d> intersectPlane(const Vec3d& pivot, const Vec3d& normal,
                                                  const Ray3d& ray) noexcept {
    const double denom = dotD(ray.dir, normal);
    if (std::abs(denom) <= 1e-4) {
        return std::nullopt;
    }
    const double t = dotD(pivot - ray.origin, normal) / denom;
    return ray.origin + scaleVec(ray.dir, t);
}

[[nodiscard]] double snapValue(double value, double step) noexcept {
    if (step <= 0.0) {
        return value;
    }
    return std::round(value / step) * step;
}

[[nodiscard]] std::uint32_t axisColor(GizmoAxis axis, GizmoAxis hovered,
                                      GizmoAxis active) noexcept {
    if (axis == active || axis == hovered) {
        return kAccentColor;
    }
    switch (axis) {
    case GizmoAxis::X:
    case GizmoAxis::YZ:
        return kAxisXColor;
    case GizmoAxis::Y:
    case GizmoAxis::XZ:
        return kAxisYColor;
    case GizmoAxis::Z:
    case GizmoAxis::XY:
        return kAxisZColor;
    case GizmoAxis::Uniform:
    case GizmoAxis::None:
        return kUniformColor;
    }
    std::unreachable();
}

[[nodiscard]] std::size_t singleAxisIndex(GizmoAxis axis) noexcept {
    switch (axis) {
    case GizmoAxis::X:
        return 0;
    case GizmoAxis::Y:
        return 1;
    case GizmoAxis::Z:
        return 2;
    case GizmoAxis::None:
    case GizmoAxis::XY:
    case GizmoAxis::XZ:
    case GizmoAxis::YZ:
    case GizmoAxis::Uniform:
        return 0;
    }
    std::unreachable();
}

struct PlaneInfo {
    std::size_t u = 0;
    std::size_t v = 1;
    std::size_t normal = 2;
};

[[nodiscard]] PlaneInfo planeInfoOf(GizmoAxis axis) noexcept {
    switch (axis) {
    case GizmoAxis::XY:
        return {.u = 0, .v = 1, .normal = 2};
    case GizmoAxis::XZ:
        return {.u = 0, .v = 2, .normal = 1};
    case GizmoAxis::YZ:
        return {.u = 1, .v = 2, .normal = 0};
    case GizmoAxis::None:
    case GizmoAxis::X:
    case GizmoAxis::Y:
    case GizmoAxis::Z:
    case GizmoAxis::Uniform:
        return {.u = 0, .v = 1, .normal = 2};
    }
    std::unreachable();
}

void pushArrowHead(std::vector<GizmoSegment>& out, Vec2 tip, Vec2 base, std::uint32_t color,
                   float width, bool isActive) {
    const float dx = tip.x - base.x;
    const float dy = tip.y - base.y;
    const float len = std::sqrt((dx * dx) + (dy * dy));
    if (len < 1.0F) {
        return;
    }
    const float ux = dx / len;
    const float uy = dy / len;
    const float px = -uy;
    const float py = ux;
    constexpr float kHeadLen = 10.0F;
    constexpr float kHeadHalf = 4.5F;
    const Vec2 left{tip.x - (ux * kHeadLen) + (px * kHeadHalf),
                    tip.y - (uy * kHeadLen) + (py * kHeadHalf)};
    const Vec2 right{tip.x - (ux * kHeadLen) - (px * kHeadHalf),
                     tip.y - (uy * kHeadLen) - (py * kHeadHalf)};
    out.push_back({.a = tip, .b = left, .color = color, .width = width, .active = isActive});
    out.push_back({.a = tip, .b = right, .color = color, .width = width, .active = isActive});
}

void pushBox(std::vector<GizmoSegment>& out, Vec2 center, float half, std::uint32_t color,
             float width, bool isActive) {
    const Vec2 c0{center.x - half, center.y - half};
    const Vec2 c1{center.x + half, center.y - half};
    const Vec2 c2{center.x + half, center.y + half};
    const Vec2 c3{center.x - half, center.y + half};
    out.push_back({.a = c0, .b = c1, .color = color, .width = width, .active = isActive});
    out.push_back({.a = c1, .b = c2, .color = color, .width = width, .active = isActive});
    out.push_back({.a = c2, .b = c3, .color = color, .width = width, .active = isActive});
    out.push_back({.a = c3, .b = c0, .color = color, .width = width, .active = isActive});
}

} // namespace

std::optional<Vec2> ViewProjection::project(const Vec3d& world) const noexcept {
    if (width <= 0.0F || height <= 0.0F) {
        return std::nullopt;
    }
    const CameraBasis basis = cameraBasisOf(cameraRot);
    const Vec3d rel = world - cameraPos;
    const double vx = dotD(rel, basis.right);
    const double vy = dotD(rel, basis.up);
    const double depth = dotD(rel, basis.forward);
    const double aspect = static_cast<double>(width) / static_cast<double>(height);
    double ndcX = 0.0;
    double ndcY = 0.0;
    if (isOrthographic()) {
        const double halfH = 0.5 * static_cast<double>(orthographicHeight);
        const double halfW = halfH * aspect;
        if (halfH <= kEps || halfW <= kEps) {
            return std::nullopt;
        }
        ndcX = vx / halfW;
        ndcY = -vy / halfH;
    } else {
        if (depth <= static_cast<double>(nearPlane)) {
            return std::nullopt;
        }
        const double tanHalf = std::tan(0.5 * static_cast<double>(verticalFov));
        if (tanHalf <= kEps) {
            return std::nullopt;
        }
        ndcX = vx / (depth * tanHalf * aspect);
        ndcY = -vy / (depth * tanHalf);
    }
    return Vec2{static_cast<float>(((ndcX * 0.5) + 0.5) * static_cast<double>(width)),
                static_cast<float>(((ndcY * 0.5) + 0.5) * static_cast<double>(height))};
}

Ray3d ViewProjection::screenRay(Vec2 px) const noexcept {
    const CameraBasis basis = cameraBasisOf(cameraRot);
    if (width <= 0.0F || height <= 0.0F) {
        return {.origin = cameraPos, .dir = basis.forward};
    }
    const double ndcX = ((static_cast<double>(px.x) / static_cast<double>(width)) * 2.0) - 1.0;
    const double ndcY = 1.0 - ((static_cast<double>(px.y) / static_cast<double>(height)) * 2.0);
    const double aspect = static_cast<double>(width) / static_cast<double>(height);
    if (isOrthographic()) {
        const double halfH = 0.5 * static_cast<double>(orthographicHeight);
        const double halfW = halfH * aspect;
        const Vec3d origin =
            cameraPos + scaleVec(basis.right, ndcX * halfW) + scaleVec(basis.up, ndcY * halfH);
        return {.origin = origin, .dir = basis.forward};
    }
    const double tanHalf = std::tan(0.5 * static_cast<double>(verticalFov));
    const Vec3d dir = basis.forward + scaleVec(basis.right, ndcX * tanHalf * aspect) +
                      scaleVec(basis.up, ndcY * tanHalf);
    return {.origin = cameraPos, .dir = normalizeD(dir)};
}

double ViewProjection::worldScaleAt(const Vec3d& pivot, float targetPixels) const noexcept {
    if (height <= 0.0F) {
        return 1.0;
    }
    const double frac = static_cast<double>(targetPixels) / static_cast<double>(height);
    if (isOrthographic()) {
        return std::max(frac * static_cast<double>(orthographicHeight), 1e-4);
    }
    const CameraBasis basis = cameraBasisOf(cameraRot);
    const double depth =
        std::max(dotD(pivot - cameraPos, basis.forward), static_cast<double>(nearPlane));
    const double screenWorldHeight = 2.0 * depth * std::tan(0.5 * static_cast<double>(verticalFov));
    return std::max(frac * screenWorldHeight, 1e-4);
}

std::array<Vec3d, 3> GizmoController::basisAxes(const Quat& orientation) const noexcept {
    if (space_ == GizmoSpace::World && mode_ != GizmoMode::Scale) {
        return {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
    }
    const Quat q = normalize(orientation);
    return {{toVec3d(rotate(q, {1.0F, 0.0F, 0.0F})), toVec3d(rotate(q, {0.0F, 1.0F, 0.0F})),
             toVec3d(rotate(q, {0.0F, 0.0F, 1.0F}))}};
}

namespace {

[[nodiscard]] GizmoAxis hitTestSingleAxes(const ViewProjection& view, const Vec3d& pivot,
                                          const std::array<Vec3d, 3>& axes, double scale,
                                          Vec2 originPx, Vec2 pointerPx) noexcept {
    constexpr std::array<GizmoAxis, 3> kSingleAxes{GizmoAxis::X, GizmoAxis::Y, GizmoAxis::Z};
    float bestDist = kHitThresholdPx;
    GizmoAxis bestAxis = GizmoAxis::None;
    for (std::size_t i = 0; i < 3; ++i) {
        const auto tipPx = view.project(pivot + scaleVec(axes[i], scale));
        if (!tipPx) {
            continue;
        }
        const float dist = distPointToSegment(pointerPx, originPx, *tipPx);
        if (dist < bestDist) {
            bestDist = dist;
            bestAxis = kSingleAxes[i];
        }
    }
    return bestAxis;
}

/// Seen from the side, the handle of a plane would only cover the axes.
[[nodiscard]] bool planeFacesView(const ViewProjection& view, const Vec3d& pivot,
                                  const Vec3d& normal) noexcept {
    constexpr double kLeastFacing = 0.15;
    const Vec3d towards = view.isOrthographic() ? cameraBasisOf(view.cameraRot).forward
                                                : normalizeD(pivot - view.cameraPos);
    return std::abs(dotD(towards, normal)) >= kLeastFacing;
}

[[nodiscard]] GizmoAxis hitTestMovePlanes(const ViewProjection& view, const Vec3d& pivot,
                                          const std::array<Vec3d, 3>& axes, double scale,
                                          Vec2 pointerPx) noexcept {
    constexpr std::array<GizmoAxis, 3> kPlanes{GizmoAxis::XY, GizmoAxis::XZ, GizmoAxis::YZ};
    for (const GizmoAxis planeAxis : kPlanes) {
        const PlaneInfo p = planeInfoOf(planeAxis);
        if (!planeFacesView(view, pivot, axes[p.normal])) {
            continue;
        }
        const auto p0 = view.project(pivot + scaleVec(axes[p.u], scale * kPlaneMin) +
                                     scaleVec(axes[p.v], scale * kPlaneMin));
        const auto p1 = view.project(pivot + scaleVec(axes[p.u], scale * kPlaneMax) +
                                     scaleVec(axes[p.v], scale * kPlaneMin));
        const auto p2 = view.project(pivot + scaleVec(axes[p.u], scale * kPlaneMax) +
                                     scaleVec(axes[p.v], scale * kPlaneMax));
        const auto p3 = view.project(pivot + scaleVec(axes[p.u], scale * kPlaneMin) +
                                     scaleVec(axes[p.v], scale * kPlaneMax));
        if (p0 && p1 && p2 && p3 && pointInQuad(pointerPx, {*p0, *p1, *p2, *p3})) {
            return planeAxis;
        }
    }
    return GizmoAxis::None;
}

[[nodiscard]] GizmoAxis hitTestRotateRings(const ViewProjection& view, const Vec3d& pivot,
                                           const std::array<Vec3d, 3>& axes, double scale,
                                           Vec2 pointerPx) noexcept {
    constexpr std::array<GizmoAxis, 3> kSingleAxes{GizmoAxis::X, GizmoAxis::Y, GizmoAxis::Z};
    float bestDist = kHitThresholdPx;
    GizmoAxis bestAxis = GizmoAxis::None;
    for (std::size_t i = 0; i < 3; ++i) {
        const Vec3d& u = axes[(i + 1) % 3];
        const Vec3d& v = axes[(i + 2) % 3];
        for (std::size_t s = 0; s < kRingSegments; ++s) {
            const double a0 =
                (2.0 * kPiD * static_cast<double>(s)) / static_cast<double>(kRingSegments);
            const double a1 =
                (2.0 * kPiD * static_cast<double>(s + 1)) / static_cast<double>(kRingSegments);
            const auto p0 = view.project(pivot + scaleVec(u, std::cos(a0) * scale) +
                                         scaleVec(v, std::sin(a0) * scale));
            const auto p1 = view.project(pivot + scaleVec(u, std::cos(a1) * scale) +
                                         scaleVec(v, std::sin(a1) * scale));
            if (!p0 || !p1) {
                continue;
            }
            const float dist = distPointToSegment(pointerPx, *p0, *p1);
            if (dist < bestDist) {
                bestDist = dist;
                bestAxis = kSingleAxes[i];
            }
        }
    }
    return bestAxis;
}

[[nodiscard]] DragDelta computeMoveDrag(GizmoAxis activeAxis, const Vec3d& pivot,
                                        const std::array<Vec3d, 3>& dragAxes, double startAxisParam,
                                        bool hasStartPlaneHit, const Vec3d& startPlaneHit,
                                        const Ray3d& ray, const SnapSettings& snap) noexcept {
    DragDelta result;
    if (activeAxis == GizmoAxis::X || activeAxis == GizmoAxis::Y || activeAxis == GizmoAxis::Z) {
        const Vec3d& axisDir = dragAxes[singleAxisIndex(activeAxis)];
        double delta = closestAxisParam(pivot, axisDir, ray) - startAxisParam;
        if (snap.enabled && snap.moveStep > 0.0) {
            delta = snapValue(delta, snap.moveStep);
        }
        result.translation = scaleVec(axisDir, delta);
        return result;
    }
    if ((activeAxis == GizmoAxis::XY || activeAxis == GizmoAxis::XZ ||
         activeAxis == GizmoAxis::YZ) &&
        hasStartPlaneHit) {
        const PlaneInfo p = planeInfoOf(activeAxis);
        if (const auto hit = intersectPlane(pivot, dragAxes[p.normal], ray); hit) {
            const Vec3d diff = *hit - startPlaneHit;
            double du = dotD(diff, dragAxes[p.u]);
            double dv = dotD(diff, dragAxes[p.v]);
            if (snap.enabled && snap.moveStep > 0.0) {
                du = snapValue(du, snap.moveStep);
                dv = snapValue(dv, snap.moveStep);
            }
            result.translation = scaleVec(dragAxes[p.u], du) + scaleVec(dragAxes[p.v], dv);
        }
    }
    return result;
}

[[nodiscard]] DragDelta computeRotateDrag(GizmoAxis activeAxis, const Vec3d& pivot,
                                          const std::array<Vec3d, 3>& dragAxes,
                                          bool hasStartPlaneHit, const Vec3d& startPlaneHit,
                                          Vec2 startPointerPx, Vec2 pointerPx, const Ray3d& ray,
                                          const SnapSettings& snap) noexcept {
    DragDelta result;
    if (activeAxis != GizmoAxis::X && activeAxis != GizmoAxis::Y && activeAxis != GizmoAxis::Z) {
        return result;
    }
    const Vec3d& axisDir = dragAxes[singleAxisIndex(activeAxis)];
    double angle = 0.0;
    const auto hit = intersectPlane(pivot, axisDir, ray);
    if (hasStartPlaneHit && hit) {
        const Vec3d v0 = startPlaneHit - pivot;
        const Vec3d v1 = *hit - pivot;
        if (lengthD(v0) > kEps && lengthD(v1) > kEps) {
            const Vec3d n0 = normalizeD(v0);
            const Vec3d n1 = normalizeD(v1);
            const double cosA = std::clamp(dotD(n0, n1), -1.0, 1.0);
            const double sinA = dotD(crossD(n0, n1), axisDir);
            angle = std::atan2(sinA, cosA);
        }
    } else {
        angle = static_cast<double>(pointerPx.x - startPointerPx.x) * 0.01;
    }
    if (snap.enabled && snap.rotateDegrees > 0.0F) {
        const double stepRad = static_cast<double>(snap.rotateDegrees) * (kPiD / 180.0);
        angle = snapValue(angle, stepRad);
    }
    result.rotation = normalize(quatFromAxisAngle(toVec3(axisDir), static_cast<float>(angle)));
    return result;
}

[[nodiscard]] DragDelta computeScaleDrag(GizmoAxis activeAxis, const Vec3d& pivot,
                                         const std::array<Vec3d, 3>& dragAxes,
                                         double startAxisParam, double gizmoScale,
                                         Vec2 startPointerPx, Vec2 pointerPx, const Ray3d& ray,
                                         const SnapSettings& snap) noexcept {
    DragDelta result;
    double factor = 1.0;
    if (activeAxis == GizmoAxis::Uniform) {
        const double dragPx = static_cast<double>(pointerPx.x - startPointerPx.x) -
                              static_cast<double>(pointerPx.y - startPointerPx.y);
        factor = 1.0 + (dragPx / 120.0);
    } else if (activeAxis == GizmoAxis::X || activeAxis == GizmoAxis::Y ||
               activeAxis == GizmoAxis::Z) {
        const Vec3d& axisDir = dragAxes[singleAxisIndex(activeAxis)];
        const double delta = closestAxisParam(pivot, axisDir, ray) - startAxisParam;
        factor = 1.0 + (delta / std::max(gizmoScale, 1e-4));
    }
    factor = std::max(factor, 0.01);
    if (snap.enabled && snap.scaleStep > 0.0F) {
        const auto step = static_cast<double>(snap.scaleStep);
        factor = std::max(step, snapValue(factor, step));
    }
    const auto f = static_cast<float>(factor);
    switch (activeAxis) {
    case GizmoAxis::X:
        result.scale = {f, 1.0F, 1.0F};
        break;
    case GizmoAxis::Y:
        result.scale = {1.0F, f, 1.0F};
        break;
    case GizmoAxis::Z:
        result.scale = {1.0F, 1.0F, f};
        break;
    case GizmoAxis::Uniform:
        result.scale = {f, f, f};
        break;
    case GizmoAxis::None:
    case GizmoAxis::XY:
    case GizmoAxis::XZ:
    case GizmoAxis::YZ:
        break;
    }
    return result;
}

void buildMoveGeometry(const ViewProjection& view, const Vec3d& pivot,
                       const std::array<Vec3d, 3>& axes, double scale, Vec2 originPx,
                       GizmoAxis hovered, GizmoAxis active, std::vector<GizmoSegment>& out) {
    constexpr std::array<GizmoAxis, 3> kSingleAxes{GizmoAxis::X, GizmoAxis::Y, GizmoAxis::Z};
    for (std::size_t i = 0; i < 3; ++i) {
        const auto tipPx = view.project(pivot + scaleVec(axes[i], scale));
        if (!tipPx) {
            continue;
        }
        const GizmoAxis axis = kSingleAxes[i];
        const bool isActive = axis == active || axis == hovered;
        const std::uint32_t color = axisColor(axis, hovered, active);
        const float width = isActive ? 3.0F : 2.0F;
        out.push_back(
            {.a = originPx, .b = *tipPx, .color = color, .width = width, .active = isActive});
        pushArrowHead(out, *tipPx, originPx, color, width, isActive);
    }
    constexpr std::array<GizmoAxis, 3> kPlanes{GizmoAxis::XY, GizmoAxis::XZ, GizmoAxis::YZ};
    for (const GizmoAxis planeAxis : kPlanes) {
        const PlaneInfo p = planeInfoOf(planeAxis);
        if (!planeFacesView(view, pivot, axes[p.normal])) {
            continue;
        }
        const auto p0 = view.project(pivot + scaleVec(axes[p.u], scale * kPlaneMin) +
                                     scaleVec(axes[p.v], scale * kPlaneMin));
        const auto p1 = view.project(pivot + scaleVec(axes[p.u], scale * kPlaneMax) +
                                     scaleVec(axes[p.v], scale * kPlaneMin));
        const auto p2 = view.project(pivot + scaleVec(axes[p.u], scale * kPlaneMax) +
                                     scaleVec(axes[p.v], scale * kPlaneMax));
        const auto p3 = view.project(pivot + scaleVec(axes[p.u], scale * kPlaneMin) +
                                     scaleVec(axes[p.v], scale * kPlaneMax));
        if (!p0 || !p1 || !p2 || !p3) {
            continue;
        }
        const bool isActive = planeAxis == active || planeAxis == hovered;
        const std::uint32_t color = axisColor(planeAxis, hovered, active);
        const float width = isActive ? 2.5F : 1.5F;
        out.push_back({.a = *p0, .b = *p1, .color = color, .width = width, .active = isActive});
        out.push_back({.a = *p1, .b = *p2, .color = color, .width = width, .active = isActive});
        out.push_back({.a = *p2, .b = *p3, .color = color, .width = width, .active = isActive});
        out.push_back({.a = *p3, .b = *p0, .color = color, .width = width, .active = isActive});
    }
}

void buildRotateGeometry(const ViewProjection& view, const Vec3d& pivot,
                         const std::array<Vec3d, 3>& axes, double scale, GizmoAxis hovered,
                         GizmoAxis active, std::vector<GizmoSegment>& out) {
    constexpr std::array<GizmoAxis, 3> kSingleAxes{GizmoAxis::X, GizmoAxis::Y, GizmoAxis::Z};
    for (std::size_t i = 0; i < 3; ++i) {
        const GizmoAxis axis = kSingleAxes[i];
        const bool isActive = axis == active || axis == hovered;
        const std::uint32_t color = axisColor(axis, hovered, active);
        const float width = isActive ? 3.0F : 2.0F;
        const Vec3d& u = axes[(i + 1) % 3];
        const Vec3d& v = axes[(i + 2) % 3];
        for (std::size_t s = 0; s < kRingSegments; ++s) {
            const double a0 =
                (2.0 * kPiD * static_cast<double>(s)) / static_cast<double>(kRingSegments);
            const double a1 =
                (2.0 * kPiD * static_cast<double>(s + 1)) / static_cast<double>(kRingSegments);
            const auto p0 = view.project(pivot + scaleVec(u, std::cos(a0) * scale) +
                                         scaleVec(v, std::sin(a0) * scale));
            const auto p1 = view.project(pivot + scaleVec(u, std::cos(a1) * scale) +
                                         scaleVec(v, std::sin(a1) * scale));
            if (p0 && p1) {
                out.push_back(
                    {.a = *p0, .b = *p1, .color = color, .width = width, .active = isActive});
            }
        }
    }
}

} // namespace

GizmoAxis GizmoController::hitTest(const ViewProjection& view, const Vec3d& pivot,
                                   const Quat& orientation, Vec2 pointerPx) const noexcept {
    const auto originPx = view.project(pivot);
    if (!originPx) {
        return GizmoAxis::None;
    }
    const std::array<Vec3d, 3> axes = basisAxes(orientation);
    const double scale = view.worldScaleAt(pivot);
    switch (mode_) {
    case GizmoMode::Move: {
        if (const GizmoAxis plane = hitTestMovePlanes(view, pivot, axes, scale, pointerPx);
            plane != GizmoAxis::None) {
            return plane;
        }
        return hitTestSingleAxes(view, pivot, axes, scale, *originPx, pointerPx);
    }
    case GizmoMode::Rotate:
        return hitTestRotateRings(view, pivot, axes, scale, pointerPx);
    case GizmoMode::Scale:
        if (dist2D(pointerPx, *originPx) <= kUniformHitPx) {
            return GizmoAxis::Uniform;
        }
        return hitTestSingleAxes(view, pivot, axes, scale, *originPx, pointerPx);
    }
    std::unreachable();
}

void GizmoController::beginDrag(const ViewProjection& view, GizmoAxis axis, const Vec3d& pivot,
                                const Quat& orientation, const Vec3& scale,
                                Vec2 pointerPx) noexcept {
    if (axis == GizmoAxis::None) {
        endDrag();
        return;
    }
    dragging_ = true;
    activeAxis_ = axis;
    pivot_ = pivot;
    orientation_ = normalize(orientation);
    startScale_ = scale;
    dragAxes_ = basisAxes(orientation_);
    startPointerPx_ = pointerPx;
    gizmoScale_ = view.worldScaleAt(pivot_);
    hasStartPlaneHit_ = false;
    startAxisParam_ = 0.0;

    const Ray3d ray = view.screenRay(pointerPx);
    switch (mode_) {
    case GizmoMode::Move:
        if (axis == GizmoAxis::X || axis == GizmoAxis::Y || axis == GizmoAxis::Z) {
            startAxisParam_ = closestAxisParam(pivot_, dragAxes_[singleAxisIndex(axis)], ray);
        } else if (axis == GizmoAxis::XY || axis == GizmoAxis::XZ || axis == GizmoAxis::YZ) {
            const PlaneInfo p = planeInfoOf(axis);
            if (const auto hit = intersectPlane(pivot_, dragAxes_[p.normal], ray); hit) {
                startPlaneHit_ = *hit;
                hasStartPlaneHit_ = true;
            }
        }
        break;
    case GizmoMode::Rotate:
        if (axis == GizmoAxis::X || axis == GizmoAxis::Y || axis == GizmoAxis::Z) {
            if (const auto hit = intersectPlane(pivot_, dragAxes_[singleAxisIndex(axis)], ray);
                hit) {
                startPlaneHit_ = *hit;
                hasStartPlaneHit_ = true;
            }
        }
        break;
    case GizmoMode::Scale:
        if (axis == GizmoAxis::X || axis == GizmoAxis::Y || axis == GizmoAxis::Z) {
            startAxisParam_ = closestAxisParam(pivot_, dragAxes_[singleAxisIndex(axis)], ray);
        }
        break;
    }
}

DragDelta GizmoController::updateDrag(const ViewProjection& view, Vec2 pointerPx,
                                      const SnapSettings& snap) const noexcept {
    if (!dragging_ || activeAxis_ == GizmoAxis::None) {
        return {};
    }
    const Ray3d ray = view.screenRay(pointerPx);
    switch (mode_) {
    case GizmoMode::Move:
        return computeMoveDrag(activeAxis_, pivot_, dragAxes_, startAxisParam_, hasStartPlaneHit_,
                               startPlaneHit_, ray, snap);
    case GizmoMode::Rotate:
        return computeRotateDrag(activeAxis_, pivot_, dragAxes_, hasStartPlaneHit_, startPlaneHit_,
                                 startPointerPx_, pointerPx, ray, snap);
    case GizmoMode::Scale:
        return computeScaleDrag(activeAxis_, pivot_, dragAxes_, startAxisParam_, gizmoScale_,
                                startPointerPx_, pointerPx, ray, snap);
    }
    std::unreachable();
}

void GizmoController::endDrag() noexcept {
    dragging_ = false;
    activeAxis_ = GizmoAxis::None;
    hasStartPlaneHit_ = false;
}

std::vector<GizmoSegment> GizmoController::buildGeometry(const ViewProjection& view,
                                                         const Vec3d& pivot,
                                                         const Quat& orientation, GizmoAxis hovered,
                                                         GizmoAxis active) const {
    std::vector<GizmoSegment> out;
    const auto originPx = view.project(pivot);
    if (!originPx) {
        return out;
    }
    const std::array<Vec3d, 3> axes = basisAxes(orientation);
    const double scale = view.worldScaleAt(pivot);
    constexpr std::array<GizmoAxis, 3> kSingleAxes{GizmoAxis::X, GizmoAxis::Y, GizmoAxis::Z};

    switch (mode_) {
    case GizmoMode::Move:
        buildMoveGeometry(view, pivot, axes, scale, *originPx, hovered, active, out);
        return out;
    case GizmoMode::Rotate:
        buildRotateGeometry(view, pivot, axes, scale, hovered, active, out);
        return out;
    case GizmoMode::Scale: {
        for (std::size_t i = 0; i < 3; ++i) {
            const auto tipPx = view.project(pivot + scaleVec(axes[i], scale));
            if (!tipPx) {
                continue;
            }
            const GizmoAxis axis = kSingleAxes[i];
            const bool isActive = axis == active || axis == hovered;
            const std::uint32_t color = axisColor(axis, hovered, active);
            const float width = isActive ? 3.0F : 2.0F;
            out.push_back(
                {.a = *originPx, .b = *tipPx, .color = color, .width = width, .active = isActive});
            pushBox(out, *tipPx, 4.0F, color, width, isActive);
        }
        const bool uniformActive = active == GizmoAxis::Uniform || hovered == GizmoAxis::Uniform;
        const std::uint32_t uniformColor = axisColor(GizmoAxis::Uniform, hovered, active);
        pushBox(out, *originPx, 6.0F, uniformColor, uniformActive ? 2.5F : 1.5F, uniformActive);
        return out;
    }
    }
    std::unreachable();
}

} // namespace kagami::editor

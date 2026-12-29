// SPDX-License-Identifier: Apache-2.0
#include "view_lines.hpp"

#include <kagami/runtime/components.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numbers>

namespace kagami::editor {
namespace {

using runtime::Entity;
using runtime::Transform;

constexpr std::uint32_t kLight = 0xF0AD45CCU;
constexpr std::uint32_t kPath = 0xFFD28AFFU;
constexpr std::uint32_t kVolume = 0x9FB8D0AAU;
constexpr std::uint32_t kCollider = 0x7FD6C2CCU;
constexpr std::uint32_t kSensor = 0xC79BE8CCU;
constexpr std::uint32_t kGrid = 0xFFFFFF26U;
constexpr std::uint32_t kGridAxis = 0xFFFFFF59U;
constexpr int kCircleSteps = 32;
constexpr float kPointSize = 0.1F; ///< Half the box of something without a size.

[[nodiscard]] Vec3d wide(const Vec3& v) {
    return {v.x, v.y, v.z};
}
[[nodiscard]] Vec3 narrow(const Vec3d& v) {
    return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)};
}
[[nodiscard]] Vec3d along(const Vec3d& from, const Vec3& direction, double distance) {
    return {from.x + (direction.x * distance), from.y + (direction.y * distance),
            from.z + (direction.z * distance)};
}
[[nodiscard]] Vec3 times(const Vec3& a, const Vec3& b) {
    return {a.x * b.x, a.y * b.y, a.z * b.z};
}

/// Lines of a shape in the space of an entity.
struct Pen {
    std::vector<WorldLine>* lines = nullptr;
    Vec3d origin;
    Quat rotation;
    Vec3 scale{1.0F, 1.0F, 1.0F};
    std::uint32_t color = 0;

    [[nodiscard]] Vec3d at(const Vec3& local) const {
        return origin + wide(rotate(rotation, times(local, scale)));
    }
    void line(const Vec3& a, const Vec3& b) const {
        lines->push_back({.a = at(a), .b = at(b), .color = color});
    }
    void box(const Vec3& min, const Vec3& max) const {
        const auto corner = [&](unsigned bits) {
            return Vec3{(bits & 1U) != 0 ? max.x : min.x, (bits & 2U) != 0 ? max.y : min.y,
                        (bits & 4U) != 0 ? max.z : min.z};
        };
        for (unsigned from = 0; from < 8; ++from) {
            for (const unsigned axis : {1U, 2U, 4U}) {
                if ((from & axis) == 0) {
                    line(corner(from), corner(from | axis));
                }
            }
        }
    }
    /// From `begin` to `end` in radians, where u and v are at right angles.
    void arc(const Vec3& center, const Vec3& u, const Vec3& v, float begin = 0.0F,
             float end = 2.0F * std::numbers::pi_v<float>) const {
        const auto point = [&](int step) {
            const float angle = begin + ((end - begin) * static_cast<float>(step) /
                                         static_cast<float>(kCircleSteps));
            return center + (u * std::cos(angle)) + (v * std::sin(angle));
        };
        for (int step = 0; step < kCircleSteps; ++step) {
            line(point(step), point(step + 1));
        }
    }
    void sphere(const Vec3& center, float radius) const {
        const Vec3 x{radius, 0, 0};
        const Vec3 y{0, radius, 0};
        const Vec3 z{0, 0, radius};
        arc(center, x, y);
        arc(center, y, z);
        arc(center, z, x);
    }
    /// From the origin along `axis`, which has the length of the cone; `u` and `v` to its edge.
    void cone(const Vec3& axis, const Vec3& u, const Vec3& v) const {
        arc(axis, u, v);
        for (const Vec3& side : {u, -u, v, -v}) {
            line({}, axis + side);
        }
    }
    void capsule(float radius, float halfHeight) const {
        constexpr float kHalf = std::numbers::pi_v<float>;
        const Vec3 x{radius, 0, 0};
        const Vec3 y{0, radius, 0};
        const Vec3 z{0, 0, radius};
        for (const float end : {halfHeight, -halfHeight}) {
            arc({0, end, 0}, x, z);
            arc({0, end, 0}, x, end > 0 ? y : -y, 0.0F, kHalf);
            arc({0, end, 0}, z, end > 0 ? y : -y, 0.0F, kHalf);
        }
        for (const Vec3& side : {x, -x, z, -z}) {
            line(side + Vec3{0, halfHeight, 0}, side - Vec3{0, halfHeight, 0});
        }
    }
};

[[nodiscard]] Pen penAt(std::vector<WorldLine>& lines, const Transform& place, std::uint32_t color,
                        bool scaled) {
    return {.lines = &lines,
            .origin = place.position,
            .rotation = normalize(place.rotation),
            .scale = scaled ? place.scale : Vec3{1.0F, 1.0F, 1.0F},
            .color = color};
}

[[nodiscard]] std::optional<ModelBox> boxOf(const runtime::Registry& scene, Entity entity,
                                            const ModelBoxes& boxes) {
    const auto* model = scene.get<runtime::Model>(entity);
    return model != nullptr && boxes ? boxes(model->asset) : std::nullopt;
}

void addLight(const Pen& pen, const runtime::Light& light) {
    const Vec3 ahead{0.0F, 0.0F, -1.0F};
    switch (light.kind) {
    case runtime::LightKind::Directional:
    case runtime::LightKind::Sun:
        pen.arc({}, {0.25F, 0, 0}, {0, 0.25F, 0});
        for (const Vec3& from : {Vec3{0.25F, 0, 0}, Vec3{-0.25F, 0, 0}, Vec3{0, 0.25F, 0},
                                 Vec3{0, -0.25F, 0}, Vec3{}}) {
            pen.line(from, from + ahead);
        }
        return;
    case runtime::LightKind::Spot: {
        pen.sphere({}, std::max(light.radius, 0.05F));
        constexpr float kWidest = 1.4F; // A wider cone would be a plane.
        for (const float angle : {light.outerCone, light.innerCone}) {
            if (angle > 0.0F && angle < kWidest) {
                const float edge = std::sin(angle);
                pen.cone(ahead * std::cos(angle), {edge, 0, 0}, {0, edge, 0});
            }
        }
        return;
    }
    case runtime::LightKind::Rect: {
        const float x = light.size.x * 0.5F;
        const float y = light.size.y * 0.5F;
        pen.box({-x, -y, 0}, {x, y, 0});
        pen.line({}, ahead * 0.5F);
        return;
    }
    }
}

struct MirrorFace {
    Vec3d center;
    Vec3 u; ///< To the middle of a side.
    Vec3 v;
    Vec3 normal;
};

[[nodiscard]] std::optional<MirrorFace> faceOf(const runtime::Registry& scene, Entity entity) {
    const auto* mirror = scene.get<runtime::Mirror>(entity);
    const auto* place = scene.get<Transform>(entity);
    if (mirror == nullptr || place == nullptr) {
        return std::nullopt;
    }
    const Quat turn = normalize(place->rotation);
    const auto turned = [&](const Vec3& local) { return rotate(turn, times(local, place->scale)); };
    MirrorFace face{.center = place->position + wide(turned(mirror->center)),
                    .u = turned(mirror->halfU),
                    .v = turned(mirror->halfV)};
    face.normal = normalize(cross(face.u, face.v));
    return face;
}

struct MirrorHit {
    Vec3d point;
    Vec3 out;
    double distance = 0.0;
};

/// The nearest mirror whose front the ray meets.
[[nodiscard]] std::optional<MirrorHit> hitMirror(const runtime::Registry& scene, const Vec3d& from,
                                                 const Vec3& direction) {
    constexpr double kLeast = 1e-3; // Not the mirror that it leaves.
    std::optional<MirrorHit> nearest;
    for (const Entity entity : scene.entities()) {
        const auto face = faceOf(scene, entity);
        const float facing = face ? dot(face->normal, direction) : 0.0F;
        if (!face || facing >= -1e-5F) {
            continue;
        }
        const Vec3 towards = narrow(face->center - from);
        const double distance = dot(towards, face->normal) / facing;
        if (distance < kLeast || (nearest && nearest->distance <= distance)) {
            continue;
        }
        const Vec3d point = along(from, direction, distance);
        const Vec3 inside = narrow(point - face->center);
        if (std::abs(dot(inside, face->u)) <= dot(face->u, face->u) &&
            std::abs(dot(inside, face->v)) <= dot(face->v, face->v)) {
            nearest = MirrorHit{.point = point,
                                .out = direction - (face->normal * (2.0F * facing)),
                                .distance = distance};
        }
    }
    return nearest;
}

void addRay(std::vector<WorldLine>& lines, const runtime::Registry& scene, Vec3d from,
            Vec3 direction) {
    constexpr int kMostMirrors = 8;
    constexpr double kEnd = 20.0; ///< Meters behind the last mirror.
    for (int i = 0; i < kMostMirrors; ++i) {
        const auto hit = hitMirror(scene, from, direction);
        if (!hit) {
            break;
        }
        lines.push_back({.a = from, .b = hit->point, .color = kPath});
        from = hit->point;
        direction = hit->out;
    }
    lines.push_back({.a = from, .b = along(from, direction, kEnd), .color = kPath});
}

} // namespace

std::optional<std::pair<Vec2, Vec2>> projectLine(const ViewProjection& view, Vec3d a, Vec3d b) {
    if (!view.isOrthographic()) {
        const Vec3 forward = rotate(normalize(view.cameraRot), Vec3{0.0F, 0.0F, -1.0F});
        const double least = view.nearPlane * 1.01;
        const auto depth = [&](const Vec3d& point) {
            const Vec3d away = point - view.cameraPos;
            return (away.x * forward.x) + (away.y * forward.y) + (away.z * forward.z);
        };
        const double depthA = depth(a);
        const double depthB = depth(b);
        if (depthA < least && depthB < least) {
            return std::nullopt;
        }
        const auto cut = [&](Vec3d& behind, double at, const Vec3d& front, double frontAt) {
            const double share = (least - at) / (frontAt - at);
            behind = {std::lerp(behind.x, front.x, share), std::lerp(behind.y, front.y, share),
                      std::lerp(behind.z, front.z, share)};
        };
        if (depthA < least) {
            cut(a, depthA, b, depthB);
        } else if (depthB < least) {
            cut(b, depthB, a, depthA);
        }
    }
    const auto from = view.project(a);
    const auto to = view.project(b);
    return from && to ? std::optional(std::pair(*from, *to)) : std::nullopt;
}

void addBounds(std::vector<WorldLine>& lines, const runtime::Registry& scene, Entity entity,
               const ModelBoxes& boxes, std::uint32_t color) {
    const auto* place = scene.get<Transform>(entity);
    if (place == nullptr) {
        return;
    }
    if (const auto box = boxOf(scene, entity, boxes)) {
        penAt(lines, *place, color, true).box(box->min, box->max);
    } else {
        penAt(lines, *place, color, false)
            .box({-kPointSize, -kPointSize, -kPointSize}, {kPointSize, kPointSize, kPointSize});
    }
}

std::optional<Sphere> sphereAround(const runtime::Registry& scene, std::span<const Entity> entities,
                                   const ModelBoxes& boxes) {
    std::vector<WorldLine> edges;
    for (const Entity entity : entities) {
        addBounds(edges, scene, entity, boxes, 0);
    }
    if (edges.empty()) {
        return std::nullopt;
    }
    Vec3d min = edges.front().a;
    Vec3d max = min;
    for (const WorldLine& edge : edges) {
        for (const Vec3d& point : {edge.a, edge.b}) {
            min = {std::min(min.x, point.x), std::min(min.y, point.y), std::min(min.z, point.z)};
            max = {std::max(max.x, point.x), std::max(max.y, point.y), std::max(max.z, point.z)};
        }
    }
    return Sphere{.center = {(min.x + max.x) / 2, (min.y + max.y) / 2, (min.z + max.z) / 2},
                  .radius = std::hypot(max.x - min.x, max.y - min.y, max.z - min.z) / 2};
}

void addGrid(std::vector<WorldLine>& lines, const ViewProjection& view) {
    constexpr int kHalf = 20;
    const double away =
        view.isOrthographic() ? view.orthographicHeight : std::abs(view.cameraPos.y) * 2.0;
    const double step = std::pow(10.0, std::clamp(std::round(std::log10(away / 8.0)), 0.0, 3.0));
    const double middleX = std::round(view.cameraPos.x / step) * step;
    const double middleZ = std::round(view.cameraPos.z / step) * step;
    const double reach = kHalf * step;
    for (int i = -kHalf; i <= kHalf; ++i) {
        const double x = middleX + (i * step);
        const double z = middleZ + (i * step);
        lines.push_back({.a = {x, 0, middleZ - reach},
                         .b = {x, 0, middleZ + reach},
                         .color = std::abs(x) < step / 2 ? kGridAxis : kGrid});
        lines.push_back({.a = {middleX - reach, 0, z},
                         .b = {middleX + reach, 0, z},
                         .color = std::abs(z) < step / 2 ? kGridAxis : kGrid});
    }
}

void addShape(std::vector<WorldLine>& lines, const runtime::Registry& scene, Entity entity) {
    const auto* place = scene.get<Transform>(entity);
    if (place == nullptr) {
        return;
    }
    if (const auto* light = scene.get<runtime::Light>(entity)) {
        addLight(penAt(lines, *place, kLight, false), *light);
    }
    const Pen volume = penAt(lines, *place, kVolume, true);
    const Vec3 half{0.5F, 0.5F, 0.5F};
    if (const auto* fog = scene.get<runtime::FogVolume>(entity)) {
        if (fog->shape == runtime::FogVolumeShape::Box) {
            volume.box(-half, half);
        } else {
            volume.sphere({}, 0.5F);
        }
    }
    if (scene.get<runtime::Decal>(entity) != nullptr) {
        volume.box(-half, half);
    }
    if (const auto* emitter = scene.get<runtime::ParticleEmitter>(entity)) {
        const float edge = std::sin(emitter->coneAngle);
        penAt(lines, *place, kVolume, false)
            .cone({0, std::cos(emitter->coneAngle), 0}, {edge, 0, 0}, {0, 0, edge});
    }
    if (const auto* sound = scene.get<runtime::AudioSource>(entity);
        sound != nullptr && sound->spatial != 0) {
        penAt(lines, *place, kVolume, false).sphere({}, sound->minDistance);
    }
}

void addCollider(std::vector<WorldLine>& lines, const runtime::Registry& scene, Entity entity,
                 const ModelBoxes& boxes) {
    const auto* place = scene.get<Transform>(entity);
    if (place == nullptr) {
        return;
    }
    if (const auto* character = scene.get<runtime::Character>(entity)) {
        Pen pen = penAt(lines, *place, kCollider, false);
        pen.origin.y += character->radius + character->halfHeight; // The entity is at the feet.
        pen.rotation = {};
        pen.capsule(character->radius, character->halfHeight);
    }
    const auto* body = scene.get<runtime::RigidBody>(entity);
    if (body == nullptr) {
        return;
    }
    // Physics knows no scale but that of a collider.
    const Quat turn = normalize(place->rotation);
    Pen pen{.lines = &lines,
            .origin = place->position + wide(rotate(turn, body->offset)),
            .rotation = turn * normalize(body->offsetRotation),
            .color = body->role == runtime::BodyRole::Solid ? kCollider : kSensor};
    switch (body->shape) {
    case runtime::ShapeKind::Box:
        pen.box(-body->halfExtents, body->halfExtents);
        return;
    case runtime::ShapeKind::Sphere:
        pen.sphere({}, body->radius);
        return;
    case runtime::ShapeKind::Capsule:
        pen.capsule(body->radius, body->halfHeight);
        return;
    case runtime::ShapeKind::Collider:
        if (const auto box = boxes ? boxes(body->collider) : std::nullopt) {
            pen.scale = body->shapeScale;
            pen.box(box->min, box->max);
        }
        return;
    }
}

void addLightPath(std::vector<WorldLine>& lines, const runtime::Registry& scene, Entity entity) {
    const Vec3 ahead{0.0F, 0.0F, -1.0F};
    const auto* place = scene.get<Transform>(entity);
    if (place == nullptr) {
        return;
    }
    if (const auto* light = scene.get<runtime::Light>(entity);
        light != nullptr && light->kind != runtime::LightKind::Sun &&
        light->kind != runtime::LightKind::Directional) {
        addRay(lines, scene, place->position, rotate(normalize(place->rotation), ahead));
    }
    const auto face = faceOf(scene, entity);
    if (!face) {
        return;
    }
    constexpr double kBefore = 10.0; ///< Meters of sunlight before the mirror.
    for (const Entity other : scene.entities()) {
        const auto* light = scene.get<runtime::Light>(other);
        const auto* from = scene.get<Transform>(other);
        if (light == nullptr || from == nullptr) {
            continue;
        }
        const bool far = light->kind == runtime::LightKind::Sun ||
                         light->kind == runtime::LightKind::Directional;
        const Vec3 direction = far ? rotate(normalize(from->rotation), ahead)
                                   : normalize(narrow(face->center - from->position));
        if (dot(direction, face->normal) >= 0.0F) {
            continue; // It shines on the back.
        }
        addRay(lines, scene, far ? along(face->center, direction, -kBefore) : from->position,
               direction);
    }
}

} // namespace kagami::editor

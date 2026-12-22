// SPDX-License-Identifier: Apache-2.0
// Semantic layout primitives validated by Tier 1 physics queries, and geometric queries
// (Charter §21.2, docs/mcp.md §3).
#include "tools.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace kagami::agent_mcp {
namespace {

/// A placement may sink this far into another body (contact slop), meters.
constexpr float kPenetrationTolerance = 0.005F;
/// Gap left between a placed entity and its support, meters.
constexpr double kClearance = 0.001;
/// Rays for supports start this far above the entity's top and reach this far down, meters.
constexpr double kRayLift = 0.01;
constexpr double kRayLength = 100000.0;

[[nodiscard]] Vec3d toVec3d(const Vec3& v) {
    return {v.x, v.y, v.z};
}

[[nodiscard]] std::string label(const runtime::Registry& registry, runtime::Entity entity) {
    return std::format("{} ({})", runtime::nameOf(registry, entity), entity.packed());
}

/// Smallest half extent of a penetration probe; Jolt refuses flat boxes, meters.
constexpr float kMinProbeHalfExtent = 0.001F;

/// The transform at which `box` (rotation of `start`) of `entity` rests on the first body below
/// its top at (x, z), ignoring the bodies of `placed` (which include `entity`) and characters,
/// which walk on; an error when nothing is below or the placement penetrates another body.
[[nodiscard]] Result<runtime::Transform> rest(const runtime::World& world, runtime::Entity entity,
                                              std::span<const runtime::Entity> placed,
                                              const LocalBox& box, runtime::Transform start,
                                              double x, double z) {
    std::vector<runtime::Entity> ignore(placed.begin(), placed.end());
    for (const runtime::Entity other : world.registry().entities()) {
        if (world.registry().get<runtime::Character>(other) != nullptr) {
            ignore.push_back(other);
        }
    }
    start.position.x = x;
    start.position.z = z;
    const auto [lo, hi] = worldBounds(box, {.rotation = start.rotation});
    // Probe below the middle of the bounds, which need not be the entity origin.
    const Vec3d origin{x + ((lo.x + hi.x) * 0.5), start.position.y + hi.y + kRayLift,
                       z + ((lo.z + hi.z) * 0.5)};
    const auto hit = world.castRay(origin, {0.0F, -1.0F, 0.0F}, kRayLength, ignore);
    if (!hit) {
        return std::unexpected(hit.error());
    }
    if (!*hit) {
        return makeError(ErrorCode::NotFound, std::format("no surface below [{}, {}]", x, z));
    }
    start.position.y = (*hit)->position.y - lo.y + kClearance;
    // Boxes probe as themselves; spheres and capsules as their axis-aligned bounds, since a
    // rotated cube around them would reach past their surface.
    const bool round = box.radius > 0.0F;
    const auto [placedLo, placedHi] = worldBounds(box, start);
    const Vec3d middle{(placedLo.x + placedHi.x) * 0.5, (placedLo.y + placedHi.y) * 0.5,
                       (placedLo.z + placedHi.z) * 0.5};
    const Vec3d center =
        round ? middle : start.position + toVec3d(rotate(start.rotation, box.center));
    const Vec3 half = round ? Vec3{static_cast<float>((placedHi.x - placedLo.x) * 0.5),
                                   static_cast<float>((placedHi.y - placedLo.y) * 0.5),
                                   static_cast<float>((placedHi.z - placedLo.z) * 0.5)}
                            : box.halfExtents;
    const Vec3 probe{std::max(half.x, kMinProbeHalfExtent), std::max(half.y, kMinProbeHalfExtent),
                     std::max(half.z, kMinProbeHalfExtent)};
    const auto blocking =
        world.overlapBox(center, round ? Quat{} : normalize(start.rotation * box.rotation), probe,
                         kPenetrationTolerance, ignore);
    if (!blocking) {
        return std::unexpected(blocking.error());
    }
    if (!blocking->empty()) {
        std::string names;
        for (const runtime::Entity other : *blocking) {
            names += (names.empty() ? "" : ", ") + label(world.registry(), other);
        }
        return makeError(
            ErrorCode::InvalidArgument,
            std::format("{} would penetrate {}", label(world.registry(), entity), names));
    }
    return start;
}

[[nodiscard]] yyjson_mut_val* placedJson(yyjson_mut_doc* doc, runtime::Entity entity,
                                         const runtime::Transform& transform) {
    yyjson_mut_val* obj = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, obj, "id", entity.packed());
    yyjson_mut_obj_add_val(doc, obj, "position", json::vec3(doc, transform.position));
    return obj;
}

/// A live entity with a Transform and an extent.
struct Placeable {
    runtime::Entity entity;
    runtime::Transform transform;
    LocalBox box;
};

[[nodiscard]] std::optional<Placeable> placeable(const runtime::World& world, yyjson_val const* id,
                                                 const runtime::AssetLibrary& assets) {
    const auto entity = entityOf(id, world.registry());
    if (!entity) {
        return std::nullopt;
    }
    const auto* transform = world.registry().get<runtime::Transform>(*entity);
    if (transform == nullptr) {
        return std::nullopt;
    }
    const auto box = localBox(world, *entity, assets);
    if (!box) {
        return std::nullopt;
    }
    return Placeable{.entity = *entity, .transform = *transform, .box = *box};
}

constexpr std::string_view kNotPlaceable =
    "must name a live entity with a Transform and a RigidBody or Model";

/// The distinct placeable entities of a layout_row `ids` array, checked to keep `spacing`
/// between neighbours along the unit direction (ux, uz).
[[nodiscard]] Result<std::vector<Placeable>> rowMembers(const runtime::World& world,
                                                        yyjson_val const* ids,
                                                        const runtime::AssetLibrary& assets,
                                                        double ux, double uz, double spacing) {
    std::vector<Placeable> targets;
    for (std::size_t i = 0; i < yyjson_arr_size(ids); ++i) {
        auto target = placeable(world, yyjson_arr_get(ids, i), assets);
        if (!target) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("ids[{}] {}", i, kNotPlaceable));
        }
        if (std::ranges::contains(targets, target->entity, &Placeable::entity)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("ids[{}] repeats an earlier id", i));
        }
        targets.push_back(*target);
    }
    // Neighbours must not overlap along the row, or later members would land on earlier ones.
    const auto halfAlong = [&](const Placeable& p) {
        const auto [lo, hi] = worldBounds(p.box, {.rotation = p.transform.rotation});
        return 0.5 * ((std::abs(ux) * (hi.x - lo.x)) + (std::abs(uz) * (hi.z - lo.z)));
    };
    for (std::size_t i = 1; i < targets.size(); ++i) {
        const double needed = halfAlong(targets[i - 1]) + halfAlong(targets[i]);
        if (needed > spacing) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("spacing {} m is below the {:.3f} m that ids[{}] and "
                                         "ids[{}] need along the row",
                                         spacing, needed, i - 1, i));
        }
    }
    return targets;
}
/// Where each row member rests: member i at start + i * step ([x, z]). Members ignore each
/// other wherever they are now, so each placement depends only on the rest of the scene.
[[nodiscard]] Result<std::vector<runtime::Transform>>
rowPlacements(const runtime::World& world, const std::vector<Placeable>& targets,
              std::array<double, 2> start, std::array<double, 2> step) {
    std::vector<runtime::Entity> members;
    members.reserve(targets.size());
    for (const Placeable& target : targets) {
        members.push_back(target.entity);
    }
    std::vector<runtime::Transform> placements;
    placements.reserve(targets.size());
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const Placeable& target = targets[i];
        const auto n = static_cast<double>(i);
        auto placed = rest(world, target.entity, members, target.box, target.transform,
                           start[0] + (step[0] * n), start[1] + (step[1] * n));
        if (!placed) {
            return std::unexpected(std::move(placed.error()));
        }
        placements.push_back(*placed);
    }
    return placements;
}

} // namespace

std::optional<LocalBox> localBox(const runtime::World& world, runtime::Entity entity,
                                 const runtime::AssetLibrary& assets) {
    const runtime::Registry& registry = world.registry();
    if (const auto* body = registry.get<runtime::RigidBody>(entity); body != nullptr) {
        // Physics shapes ignore Transform::scale.
        switch (body->shape) {
        case runtime::ShapeKind::Box:
            return LocalBox{.center = body->offset,
                            .halfExtents = body->halfExtents,
                            .rotation = body->offsetRotation};
        case runtime::ShapeKind::Sphere:
            return LocalBox{.center = body->offset,
                            .halfExtents = {body->radius, body->radius, body->radius},
                            .radius = body->radius};
        case runtime::ShapeKind::Capsule:
            return LocalBox{
                .center = body->offset,
                .halfExtents = {body->radius, body->halfHeight + body->radius, body->radius},
                .rotation = body->offsetRotation,
                .radius = body->radius};
        case runtime::ShapeKind::Collider: {
            const physics::Collider& collider = *world.collision()->findCollider(body->collider);
            const Vec3& s = body->shapeScale;
            const auto scaled = [&s](const Vec3& v) {
                return Vec3{v.x * s.x, v.y * s.y, v.z * s.z};
            };
            const Vec3 center = scaled((collider.boundsMin() + collider.boundsMax()) * 0.5F);
            return LocalBox{.center = body->offset + rotate(body->offsetRotation, center),
                            .halfExtents =
                                scaled((collider.boundsMax() - collider.boundsMin()) * 0.5F),
                            .rotation = body->offsetRotation};
        }
        }
    }
    const auto* model = registry.get<runtime::Model>(entity);
    const auto* transform = registry.get<runtime::Transform>(entity);
    const auto index = model != nullptr ? assets.find(model->asset) : std::nullopt;
    if (!index || transform == nullptr) {
        return std::nullopt;
    }
    const runtime::Asset& asset = assets.at(*index);
    const Vec3& s = transform->scale;
    const auto scaled = [&s](const Vec3& v) { return Vec3{v.x * s.x, v.y * s.y, v.z * s.z}; };
    return LocalBox{.center = scaled((asset.boundsMin + asset.boundsMax) * 0.5F),
                    .halfExtents = scaled((asset.boundsMax - asset.boundsMin) * 0.5F)};
}

std::pair<Vec3d, Vec3d> worldBounds(const LocalBox& box, const runtime::Transform& transform) {
    const Vec3d center = transform.position + toVec3d(rotate(transform.rotation, box.center));
    const Quat rotation = transform.rotation * box.rotation;
    if (box.radius > 0.0F) {
        const Vec3 axis = rotate(rotation, Vec3{0.0F, box.halfExtents.y - box.radius, 0.0F});
        const Vec3d extent{std::abs(axis.x) + box.radius, std::abs(axis.y) + box.radius,
                           std::abs(axis.z) + box.radius};
        return {center - extent, center + extent};
    }
    Vec3d lo{std::numeric_limits<double>::max(), std::numeric_limits<double>::max(),
             std::numeric_limits<double>::max()};
    Vec3d hi{-lo.x, -lo.y, -lo.z};
    for (std::uint32_t corner = 0; corner < 8; ++corner) {
        const Vec3 h = box.halfExtents;
        const Vec3 local{(corner & 1U) != 0 ? h.x : -h.x, (corner & 2U) != 0 ? h.y : -h.y,
                         (corner & 4U) != 0 ? h.z : -h.z};
        const Vec3d p = center + toVec3d(rotate(rotation, local));
        lo = Vec3d{std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = Vec3d{std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    return {lo, hi};
}

ToolOutput Session::place(runtime::Entity entity, const Result<runtime::Transform>& placed) {
    if (!placed) {
        return toolError(placed.error().message);
    }
    if (auto applied = apply(runtime::SetTransform{.entity = entity, .transform = *placed});
        !applied) {
        return toolError(applied.error().message);
    }
    const json::MutDoc doc = json::makeDoc();
    return toolResult(doc.get(), placedJson(doc.get(), entity, *placed));
}

ToolOutput Session::placeOn(const ToolCall& call) {
    const runtime::World& world = *targets_.world;
    const auto target = placeable(world, yyjson_obj_get(call.args, "id"), *targets_.assets);
    if (!target) {
        return toolError(std::format("id {}", kNotPlaceable));
    }
    double x = target->transform.position.x;
    double z = target->transform.position.z;
    if (yyjson_obj_get(call.args, "at") != nullptr) {
        const auto at = json::numbers<2>(call.args, "at");
        if (!at) {
            return toolError("at must be [x, z] in meters");
        }
        x = (*at)[0];
        z = (*at)[1];
    }
    return place(target->entity, rest(world, target->entity, std::array{target->entity},
                                      target->box, target->transform, x, z));
}

ToolOutput Session::placeNextTo(const ToolCall& call) {
    const runtime::World& world = *targets_.world;
    const auto target = placeable(world, yyjson_obj_get(call.args, "id"), *targets_.assets);
    const auto anchor = placeable(world, yyjson_obj_get(call.args, "anchor"), *targets_.assets);
    if (!target || !anchor || target->entity == anchor->entity) {
        return toolError(std::format("id and anchor must differ and each {}", kNotPlaceable));
    }
    const auto side = json::string(call.args, "side");
    const double gap = json::number(call.args, "gap").value_or(0.05);
    const bool validSide =
        side && (*side == "+x" || *side == "-x" || *side == "+z" || *side == "-z");
    if (!validSide || gap < 0.0 || gap > 100.0 || std::isnan(gap)) {
        return toolError("side must be one of +x, -x, +z, -z and gap in [0, 100] meters");
    }
    const auto [anchorLo, anchorHi] = worldBounds(anchor->box, anchor->transform);
    const auto [lo, hi] = worldBounds(target->box, {.rotation = target->transform.rotation});
    // Align the entity's bounds center with the anchor's on the other axis.
    double x = ((anchorLo.x + anchorHi.x) - (lo.x + hi.x)) * 0.5;
    double z = ((anchorLo.z + anchorHi.z) - (lo.z + hi.z)) * 0.5;
    if (*side == "+x") {
        x = anchorHi.x + gap - lo.x;
    } else if (*side == "-x") {
        x = anchorLo.x - gap - hi.x;
    } else if (*side == "+z") {
        z = anchorHi.z + gap - lo.z;
    } else {
        z = anchorLo.z - gap - hi.z;
    }
    // Look for the support from above both tops.
    runtime::Transform start = target->transform;
    start.position.y = std::max(start.position.y, anchorHi.y - hi.y);
    return place(target->entity,
                 rest(world, target->entity, std::array{target->entity}, target->box, start, x, z));
}

ToolOutput Session::placeRow(const ToolCall& call) {
    runtime::World& world = *targets_.world;
    const auto start = json::numbers<2>(call.args, "start");
    const auto direction = json::numbers<2>(call.args, "direction");
    const double spacing = json::number(call.args, "spacing").value_or(0.0);
    yyjson_val const* ids = yyjson_obj_get(call.args, "ids");
    const std::size_t count = yyjson_is_arr(ids) ? yyjson_arr_size(ids) : 0;
    const double length = direction ? std::hypot((*direction)[0], (*direction)[1]) : 0.0;
    if (!start || !direction || length < 1e-9 || spacing <= 0.0 || spacing > 1000.0 || count == 0 ||
        count > 64) {
        return toolError("layout_row needs ids (1-64), start [x, z], a non-zero direction [x, z] "
                         "and spacing in (0, 1000] meters");
    }
    const double ux = (*direction)[0] / length;
    const double uz = (*direction)[1] / length;
    const auto targets = rowMembers(world, ids, *targets_.assets, ux, uz, spacing);
    if (!targets) {
        return toolError(targets.error().message);
    }
    const auto placements =
        rowPlacements(world, *targets, {(*start)[0], (*start)[1]}, {ux * spacing, uz * spacing});
    if (!placements) {
        return toolError(placements.error().message);
    }
    const bool own = !world.transactionOpen();
    if ((own ? 0 : transactionCommands_) + count > policy_.maxTransactionCommands) {
        return toolError("layout_row would exceed the transaction's command budget");
    }
    // One journaled transaction: the caller's or a private one. The time budget bounds a
    // transaction across calls, so it is checked once here: a private transaction ends within
    // this call, and a deadline passing mid-row must not strand a partial row.
    if (!own && std::chrono::steady_clock::now() - transactionStart_ > policy_.maxTransactionTime) {
        return toolError("the transaction exceeded its time budget; roll it back");
    }
    if (own) {
        if (ToolOutput begun = transaction("txn_begin"); begun.isError) {
            return begun;
        }
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* placedList = yyjson_mut_arr(doc.get());
    for (std::size_t i = 0; i < count; ++i) {
        const auto applied = world.apply(
            runtime::SetTransform{.entity = (*targets)[i].entity, .transform = (*placements)[i]});
        // Loaded and applied transforms are valid, and a placement only moves one.
        KAGAMI_ASSERT(applied.has_value(), "a row placement was refused");
        yyjson_mut_arr_append(placedList,
                              placedJson(doc.get(), (*targets)[i].entity, (*placements)[i]));
    }
    if (own) {
        const Result<void> committed = world.commit();
        KAGAMI_ASSERT(committed.has_value(), "the row's own transaction is open");
    } else {
        transactionCommands_ += count;
    }
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_val(doc.get(), root, "placed", placedList);
    return toolResult(doc.get(), root);
}

ToolOutput Session::raycast(const ToolCall& call) const {
    const auto origin = json::numbers<3>(call.args, "origin");
    const auto direction = json::numbers<3>(call.args, "direction");
    const double maxDistance = json::number(call.args, "max_distance").value_or(1000.0);
    const auto invalid = [] {
        return toolError("query_raycast needs origin [x, y, z], a non-zero direction [x, y, z] "
                         "and max_distance in (0, 1e6] meters");
    };
    if (!origin || !direction || maxDistance <= 0.0 || maxDistance > 1e6) {
        return invalid();
    }
    const double length = std::hypot((*direction)[0], (*direction)[1], (*direction)[2]);
    if (length < 1e-9 || !std::isfinite(length)) {
        return invalid();
    }
    const Vec3 unit{static_cast<float>((*direction)[0] / length),
                    static_cast<float>((*direction)[1] / length),
                    static_cast<float>((*direction)[2] / length)};
    const runtime::World& world = *targets_.world;
    const auto cast = world.castRay({(*origin)[0], (*origin)[1], (*origin)[2]}, unit, maxDistance);
    if (!cast) {
        return invalid();
    }
    const std::optional<runtime::RayHit>& hit = *cast;
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_obj_add_bool(d, root, "hit", hit.has_value());
    if (hit) {
        yyjson_mut_obj_add_uint(d, root, "id", hit->entity.packed());
        const std::string_view name = runtime::nameOf(world.registry(), hit->entity);
        yyjson_mut_obj_add_strncpy(d, root, "name", name.data(), name.size());
        yyjson_mut_obj_add_val(d, root, "position", json::vec3(d, hit->position));
        yyjson_mut_obj_add_val(d, root, "normal", json::vec3(d, hit->normal));
        yyjson_mut_obj_add_real(d, root, "distance", hit->distance);
    }
    return toolResult(d, root);
}

ToolOutput Session::overlap(const ToolCall& call) const {
    const auto center = json::numbers<3>(call.args, "center");
    const auto half = json::numbers<3>(call.args, "half_extents");
    const auto inRange = [](double h) { return h > 0.0 && h <= 1e5; };
    if (!center || !half || !std::ranges::all_of(*half, inRange)) {
        return toolError("query_overlap needs center [x, y, z] and half_extents [x, y, z] in "
                         "(0, 1e5] meters");
    }
    Quat rotation{};
    if (yyjson_obj_get(call.args, "rotation") != nullptr) {
        const auto q = json::numbers<4>(call.args, "rotation");
        const double norm =
            q ? std::hypot(std::hypot((*q)[0], (*q)[1]), std::hypot((*q)[2], (*q)[3])) : 0.0;
        if (!q || norm < 1e-6 || !std::isfinite(norm)) {
            return toolError("rotation must be a non-zero quaternion [x, y, z, w]");
        }
        rotation = Quat{static_cast<float>((*q)[0] / norm), static_cast<float>((*q)[1] / norm),
                        static_cast<float>((*q)[2] / norm), static_cast<float>((*q)[3] / norm)};
    }
    const runtime::World& world = *targets_.world;
    const auto found =
        world.overlapBox({(*center)[0], (*center)[1], (*center)[2]}, rotation,
                         {static_cast<float>((*half)[0]), static_cast<float>((*half)[1]),
                          static_cast<float>((*half)[2])},
                         0.01F);
    if (!found) {
        return toolError(found.error().message);
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_val* list = yyjson_mut_arr(doc.get());
    for (const runtime::Entity entity : *found) {
        yyjson_mut_val* item = yyjson_mut_arr_add_obj(doc.get(), list);
        yyjson_mut_obj_add_uint(doc.get(), item, "id", entity.packed());
        const std::string_view name = runtime::nameOf(world.registry(), entity);
        yyjson_mut_obj_add_strncpy(doc.get(), item, "name", name.data(), name.size());
    }
    yyjson_mut_obj_add_val(doc.get(), root, "entities", list);
    return toolResult(doc.get(), root);
}

} // namespace kagami::agent_mcp

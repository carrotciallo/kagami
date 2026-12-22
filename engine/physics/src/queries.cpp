// SPDX-License-Identifier: Apache-2.0
// Rays, sweeps and overlaps against the bodies (Charter §21.2 semantic layout validation, MCP
// geometric queries, scripts).
//
// The broad phase rounds to single precision and its boxes depend on how the tree was built. It
// only proposes bodies here: every query grows its box by more than the rounding error, so that no
// result hangs on a box test, and the exact tests of the narrow phase decide.
#include "world_impl.hpp"

#include <Jolt/Physics/Collision/AABoxCast.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/ShapeCast.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <span>
#include <utility>
#include <variant>

namespace kagami::physics {

namespace {

[[nodiscard]] bool inRange(double value) {
    return std::abs(value) <= kMaxCoordinate; // False for NaN.
}

[[nodiscard]] bool inRange(const Vec3d& v) {
    return inRange(v.x) && inRange(v.y) && inRange(v.z);
}

[[nodiscard]] bool inRange(const Vec3& v) {
    return inRange(v.x) && inRange(v.y) && inRange(v.z);
}

[[nodiscard]] bool isUnit(float lengthSq) {
    return std::abs(lengthSq - 1.0F) <= 1e-3F; // False for NaN.
}

[[nodiscard]] bool isSize(float value) {
    return value > 0.0F && inRange(value);
}

[[nodiscard]] Result<void> checkShape(const ShapeDesc& shape, const Pose& pose) {
    if (!inRange(pose.position) || !isUnit(toJolt(pose.rotation).LengthSq()) ||
        !inRange(shape.offset) || !isUnit(toJolt(shape.rotation).LengthSq())) {
        return makeError(ErrorCode::InvalidArgument,
                         "a query shape needs a position within 1e9 m and a unit rotation");
    }
    const auto valid = [&] {
        switch (shape.type) {
        case ShapeType::Box:
            return isSize(shape.halfExtents.x) && isSize(shape.halfExtents.y) &&
                   isSize(shape.halfExtents.z);
        case ShapeType::Sphere:
            return isSize(shape.radius);
        case ShapeType::Capsule:
            return isSize(shape.radius) && isSize(shape.halfHeight);
        case ShapeType::Collider:
            KAGAMI_ASSERT(shape.collider != nullptr, "a Collider shape needs a collider");
            return isSize(shape.scale.x) && isSize(shape.scale.y) && isSize(shape.scale.z) &&
                   shape.collider->impl().shape->IsValidScale(toJolt(shape.scale));
        }
        KAGAMI_ASSERT(false, "invalid ShapeType");
        return false;
    };
    if (!valid()) {
        return makeError(
            ErrorCode::InvalidArgument,
            "a query shape needs positive sizes up to 1e9 m, and a collider a scale that "
            "it supports");
    }
    return {};
}

/// A ShapeDesc at a pose, as Jolt queries take it, without an allocation. The desc is valid.
class QueryShape {
public:
    QueryShape(const ShapeDesc& desc, const Pose& pose) {
        switch (desc.type) {
        case ShapeType::Box: {
            const JPH::Vec3 halfExtents = toJolt(desc.halfExtents);
            hold(primitive_.emplace<JPH::BoxShape>(
                halfExtents, std::min(JPH::cDefaultConvexRadius, halfExtents.ReduceMin() * 0.5F)));
            break;
        }
        case ShapeType::Sphere:
            hold(primitive_.emplace<JPH::SphereShape>(desc.radius));
            break;
        case ShapeType::Capsule:
            hold(primitive_.emplace<JPH::CapsuleShape>(desc.halfHeight, desc.radius));
            break;
        case ShapeType::Collider:
            shape_ = desc.collider->impl().shape.GetPtr();
            scale_ = toJolt(desc.scale);
            break;
        }
        centerOfMass_ =
            JPH::RMat44::sRotationTranslation(toJolt(pose.rotation), toJolt(pose.position)) *
            JPH::Mat44::sRotationTranslation(toJolt(desc.rotation), toJolt(desc.offset))
                .PreTranslated(scale_ * shape_->GetCenterOfMass());
    }

    [[nodiscard]] const JPH::Shape* shape() const { return shape_; }
    [[nodiscard]] JPH::Vec3 scale() const { return scale_; }
    [[nodiscard]] const JPH::RMat44& centerOfMass() const { return centerOfMass_; }

private:
    void hold(const JPH::Shape& shape) {
        shape.SetEmbedded();
        shape_ = &shape;
    }

    std::variant<std::monostate, JPH::BoxShape, JPH::SphereShape, JPH::CapsuleShape> primitive_;
    const JPH::Shape* shape_ = nullptr;
    JPH::Vec3 scale_ = JPH::Vec3::sOne();
    JPH::RMat44 centerOfMass_ = JPH::RMat44::sIdentity();
};

/// More than single precision rounds coordinates near `bounds` and `displacement` away from it.
[[nodiscard]] JPH::Vec3 broadPhaseMargin(const JPH::AABox& bounds, JPH::Vec3Arg displacement) {
    const float reach = JPH::Vec3::sMax(bounds.mMin.Abs(), bounds.mMax.Abs()).ReduceMax() +
                        displacement.Abs().ReduceMax();
    return JPH::Vec3::sReplicate(0.01F + (1e-6F * reach));
}

class InGroups final : public JPH::ObjectLayerFilter {
public:
    explicit InGroups(std::uint32_t groups) : groups_(groups & kAllGroups) {}
    [[nodiscard]] bool ShouldCollide(JPH::ObjectLayer layer) const override {
        return (layer & groups_) != 0;
    }

private:
    std::uint32_t groups_;
};

[[nodiscard]] bool sees(const QueryFilter& filter, const JPH::Body& body, const ContactBody& info) {
    return (filter.sensors || !body.IsSensor()) && (filter.characters || !info.character) &&
           std::ranges::find(filter.ignore, info.user) == filter.ignore.end();
}

/// Inserts `value` into the sorted first `count` values of `kept`, of which the last falls out when
/// there is no room.
template <class T, class Less>
void insertSorted(std::span<T> kept, std::uint32_t count, const T& value, Less less) {
    const std::size_t used = std::min<std::size_t>(count, kept.size());
    const auto end = kept.begin() + static_cast<std::ptrdiff_t>(used);
    const auto at = std::upper_bound(kept.begin(), end, value, less);
    if (at == kept.end()) {
        return;
    }
    std::move_backward(at, used < kept.size() ? end : end - 1, used < kept.size() ? end + 1 : end);
    *at = value;
}

enum class Want : std::uint8_t { Nearest, All };

/// Collects the hits of `Cast` with the bodies that the broad phase proposes. `Cast` tests a body
/// up to a fraction of the displacement and returns the fraction and the hit, if any.
template <class Cast>
class BodyCast final : public JPH::CastShapeBodyCollector {
public:
    BodyCast(const JPH::BodyLockInterface& bodies, const Contacts& contacts,
             const QueryFilter& filter, Want want, std::span<QueryHit> hits, const Cast& cast)
        : bodies_(&bodies), contacts_(&contacts), filter_(&filter), want_(want), hits_(hits),
          cast_(&cast) {}

    void AddHit(const JPH::BroadPhaseCastResult& proposed) override {
        const JPH::Body* body = bodies_->TryGetBody(proposed.mBodyID);
        if (body == nullptr ||
            !sees(*filter_, *body, contacts_->bodyAt(proposed.mBodyID.GetIndex()))) {
            return;
        }
        // Equally near hits must pass; the lowest user wins.
        const std::optional<std::pair<float, QueryHit>> hit =
            (*cast_)(*body, std::min(kInitialFraction, GetEarlyOutFraction() + 1e-5F));
        if (!hit) {
            return;
        }
        insertSorted(hits_, total_, hit->second, [](const QueryHit& a, const QueryHit& b) {
            return a.distance != b.distance ? a.distance < b.distance : a.user < b.user;
        });
        ++total_;
        // The grown box of an equally near body is reached earlier than the body, or at 0.
        if (want_ == Want::Nearest && hit->first < GetEarlyOutFraction()) {
            UpdateEarlyOutFraction(std::max(hit->first, FLT_MIN));
        }
    }

    [[nodiscard]] std::uint32_t total() const { return total_; }

private:
    static constexpr float kInitialFraction =
        JPH::CollisionCollectorTraitsCastShape::InitialEarlyOutFraction;

    const JPH::BodyLockInterface* bodies_;
    const Contacts* contacts_;
    const QueryFilter* filter_;
    Want want_;
    std::span<QueryHit> hits_;
    const Cast* cast_;
    std::uint32_t total_ = 0;
};

/// Runs `cast` on the bodies near the way of `bounds` along `displacement`.
template <class Cast>
[[nodiscard]] std::uint32_t castBodies(const JPH::PhysicsSystem& system, const Contacts& contacts,
                                       JPH::AABox bounds, JPH::Vec3Arg displacement,
                                       const QueryFilter& filter, Want want,
                                       std::span<QueryHit> hits, const Cast& cast) {
    bounds.ExpandBy(broadPhaseMargin(bounds, displacement));
    BodyCast<Cast> collector(system.GetBodyLockInterfaceNoLock(), contacts, filter, want, hits,
                             cast);
    system.GetBroadPhaseQuery().CastAABox({.mBox = bounds, .mDirection = displacement}, collector,
                                          {}, InGroups(filter.groups));
    return collector.total();
}

[[nodiscard]] Result<std::uint32_t> rayHits(const JPH::PhysicsSystem& system,
                                            const Contacts& contacts, const Vec3d& origin,
                                            const Vec3& direction, double maxDistance,
                                            const QueryFilter& filter, Want want,
                                            std::span<QueryHit> hits) {
    if (!inRange(origin) || !isUnit(toJolt(direction).LengthSq()) || !inRange(maxDistance) ||
        maxDistance < 0.0) {
        return makeError(ErrorCode::InvalidArgument,
                         "a ray needs an origin within 1e9 m, a unit direction and a non-negative "
                         "maximum distance up to 1e9 m");
    }
    const JPH::RRayCast ray(toJolt(origin), toJolt(direction) * static_cast<float>(maxDistance));
    JPH::RayCastSettings settings;
    settings.mBackFaceModeTriangles = JPH::EBackFaceMode::CollideWithBackFaces;
    const auto cast = [&](const JPH::Body& body,
                          float limit) -> std::optional<std::pair<float, QueryHit>> {
        const JPH::TransformedShape shape = body.GetTransformedShape();
        JPH::ClosestHitCollisionCollector<JPH::CastRayCollector> nearest;
        nearest.ResetEarlyOutFraction(limit);
        shape.CastRay(ray, settings, nearest);
        if (!nearest.HadHit()) {
            return std::nullopt;
        }
        const float fraction = nearest.mHit.mFraction;
        const JPH::SubShapeID part = nearest.mHit.mSubShapeID2;
        const JPH::RVec3 point = ray.GetPointOnRay(fraction);
        JPH::Vec3 normal = shape.GetWorldSpaceSurfaceNormal(part, point);
        if (fraction > 0.0F && normal.Dot(ray.mDirection) > 0.0F) {
            normal = -normal; // The back of a triangle.
        }
        return std::pair{fraction, QueryHit{.body = fromJolt(body.GetID()),
                                            .user = contacts.bodyAt(body.GetID().GetIndex()).user,
                                            .position = fromJolt(point),
                                            .normal = fromJolt(normal),
                                            .distance = static_cast<double>(fraction) * maxDistance,
                                            .material = contacts.materialAt(body, part)}};
    };
    const JPH::Vec3 start(ray.mOrigin);
    return castBodies(system, contacts, JPH::AABox(start, start), ray.mDirection, filter, want,
                      hits, cast);
}

[[nodiscard]] Result<std::uint32_t> shapeHits(const JPH::PhysicsSystem& system,
                                              const Contacts& contacts, const ShapeDesc& shape,
                                              const Pose& start, const Vec3& displacement,
                                              const QueryFilter& filter, Want want,
                                              std::span<QueryHit> hits) {
    if (auto checked = checkShape(shape, start); !checked) {
        return std::unexpected(checked.error());
    }
    if (shape.type == ShapeType::Collider || !inRange(displacement)) {
        return makeError(ErrorCode::InvalidArgument,
                         "a sweep needs a box, sphere or capsule and a displacement up to 1e9 m");
    }
    const JPH::Vec3 way = toJolt(displacement);
    const float length = way.Length();
    const QueryShape moving(shape, start);
    const JPH::RShapeCast sweep(moving.shape(), moving.scale(), moving.centerOfMass(), way);
    const JPH::RVec3 base = moving.centerOfMass().GetTranslation();
    JPH::ShapeCastSettings settings;
    settings.SetBackFaceMode(JPH::EBackFaceMode::CollideWithBackFaces);
    settings.mReturnDeepestPoint = true;
    const auto cast = [&](const JPH::Body& body,
                          float limit) -> std::optional<std::pair<float, QueryHit>> {
        JPH::ClosestHitCollisionCollector<JPH::CastShapeCollector> nearest;
        nearest.ResetEarlyOutFraction(limit);
        body.GetTransformedShape().CastShape(sweep, settings, base, nearest);
        if (!nearest.HadHit()) {
            return std::nullopt;
        }
        const JPH::ShapeCastResult& hit = nearest.mHit;
        const JPH::Vec3 against = -way.NormalizedOr(-JPH::Vec3::sAxisY());
        return std::pair{hit.mFraction,
                         QueryHit{.body = fromJolt(body.GetID()),
                                  .user = contacts.bodyAt(body.GetID().GetIndex()).user,
                                  .position = fromJolt(base + hit.mContactPointOn2),
                                  .normal = fromJolt((-hit.mPenetrationAxis).NormalizedOr(against)),
                                  .distance = static_cast<double>(hit.mFraction) * length,
                                  .material = contacts.materialAt(body, hit.mSubShapeID2)}};
    };
    return castBodies(system, contacts, sweep.mShapeWorldBounds, way, filter, want, hits, cast);
}

[[nodiscard]] Result<std::optional<QueryHit>> firstHit(const Result<std::uint32_t>& total,
                                                       const QueryHit& hit) {
    if (!total) {
        return std::unexpected(total.error());
    }
    return *total > 0 ? std::optional(hit) : std::nullopt;
}

/// Stops at the first contact deeper than `tolerance`.
class DeeperThan final : public JPH::CollideShapeCollector {
public:
    explicit DeeperThan(float tolerance) : tolerance_(tolerance) {}
    void AddHit(const JPH::CollideShapeResult& hit) override {
        if (hit.mPenetrationDepth > tolerance_) {
            found_ = true;
            ForceEarlyOut();
        }
    }
    [[nodiscard]] bool found() const { return found_; }

private:
    float tolerance_;
    bool found_ = false;
};

/// Collects the users of the bodies that the broad phase proposes and `Test` accepts.
template <class Test>
class BodyOverlap final : public JPH::CollideShapeBodyCollector {
public:
    BodyOverlap(const JPH::BodyLockInterface& bodies, const Contacts& contacts,
                const QueryFilter& filter, std::span<std::uint64_t> users, const Test& test)
        : bodies_(&bodies), contacts_(&contacts), filter_(&filter), users_(users), test_(&test) {}

    void AddHit(const JPH::BodyID& proposed) override {
        const JPH::Body* body = bodies_->TryGetBody(proposed);
        if (body == nullptr) {
            return;
        }
        const ContactBody& info = contacts_->bodyAt(proposed.GetIndex());
        if (sees(*filter_, *body, info) && (*test_)(*body)) {
            insertSorted(users_, total_, info.user, std::ranges::less{});
            ++total_;
        }
    }

    [[nodiscard]] std::uint32_t total() const { return total_; }

private:
    const JPH::BodyLockInterface* bodies_;
    const Contacts* contacts_;
    const QueryFilter* filter_;
    std::span<std::uint64_t> users_;
    const Test* test_;
    std::uint32_t total_ = 0;
};

} // namespace

Result<std::optional<QueryHit>> World::castRay(const Vec3d& origin, const Vec3& direction,
                                               double maxDistance,
                                               const QueryFilter& filter) const {
    QueryHit hit;
    return firstHit(rayHits(impl_->system, impl_->contacts, origin, direction, maxDistance, filter,
                            Want::Nearest, {&hit, 1}),
                    hit);
}

Result<std::uint32_t> World::castRayAll(const Vec3d& origin, const Vec3& direction,
                                        double maxDistance, const QueryFilter& filter,
                                        std::span<QueryHit> hits) const {
    return rayHits(impl_->system, impl_->contacts, origin, direction, maxDistance, filter,
                   Want::All, hits);
}

Result<std::optional<QueryHit>> World::castShape(const ShapeDesc& shape, const Pose& start,
                                                 const Vec3& displacement,
                                                 const QueryFilter& filter) const {
    QueryHit hit;
    return firstHit(shapeHits(impl_->system, impl_->contacts, shape, start, displacement, filter,
                              Want::Nearest, {&hit, 1}),
                    hit);
}

Result<std::uint32_t> World::castShapeAll(const ShapeDesc& shape, const Pose& start,
                                          const Vec3& displacement, const QueryFilter& filter,
                                          std::span<QueryHit> hits) const {
    return shapeHits(impl_->system, impl_->contacts, shape, start, displacement, filter, Want::All,
                     hits);
}

Result<std::uint32_t> World::overlapShape(const ShapeDesc& shape, const Pose& pose, float tolerance,
                                          const QueryFilter& filter,
                                          std::span<std::uint64_t> users) const {
    if (auto checked = checkShape(shape, pose); !checked) {
        return std::unexpected(checked.error());
    }
    if (tolerance < 0.0F || !inRange(tolerance)) {
        return makeError(ErrorCode::InvalidArgument, "an overlap needs a tolerance >= 0");
    }
    const QueryShape placed(shape, pose);
    const bool isMesh = placed.shape()->MustBeStatic();
    const auto test = [&](const JPH::Body& body) {
        if (isMesh && body.GetShape()->MustBeStatic()) {
            return false;
        }
        DeeperThan contact(tolerance);
        body.GetTransformedShape().CollideShape(placed.shape(), placed.scale(),
                                                placed.centerOfMass(), JPH::CollideShapeSettings{},
                                                placed.centerOfMass().GetTranslation(), contact);
        return contact.found();
    };
    JPH::AABox bounds = placed.shape()->GetWorldSpaceBounds(placed.centerOfMass(), placed.scale());
    bounds.ExpandBy(broadPhaseMargin(bounds, JPH::Vec3::sZero()));
    const JPH::PhysicsSystem& system = impl_->system;
    BodyOverlap collector(system.GetBodyLockInterfaceNoLock(), impl_->contacts, filter, users,
                          test);
    system.GetBroadPhaseQuery().CollideAABox(bounds, collector, {}, InGroups(filter.groups));
    return collector.total();
}

} // namespace kagami::physics

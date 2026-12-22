// SPDX-License-Identifier: Apache-2.0
// Cooking and loading of colliders through Jolt's binary shape streams.
#include "world_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/physics/collider.hpp>

#include <Jolt/Core/StreamIn.h>
#include <Jolt/Core/StreamOut.h>
#include <Jolt/Geometry/IndexedTriangle.h>
#include <Jolt/Geometry/Triangle.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::physics {
namespace {

/// Coordinates beyond this overflow the single-precision mass properties of large hulls.
constexpr float kMaxCoordinate = 1e4F;
constexpr float kMinHullThickness = 1e-3F;

class ByteSink final : public JPH::StreamOut {
public:
    void WriteBytes(const void* data, std::size_t size) override {
        const std::span source(static_cast<const std::byte*>(data), size);
        bytes.insert(bytes.end(), source.begin(), source.end());
    }
    [[nodiscard]] bool IsFailed() const override { return false; }

    std::vector<std::byte> bytes;
};

class ByteSource final : public JPH::StreamIn {
public:
    explicit ByteSource(std::span<const std::byte> bytes) : bytes_(bytes) {}

    void ReadBytes(void* data, std::size_t size) override {
        if (size > bytes_.size()) {
            overrun_ = true;
            bytes_ = {};
            std::memset(data, 0, size);
            return;
        }
        if (size != 0) {
            std::memcpy(data, bytes_.data(), size);
            bytes_ = bytes_.subspan(size);
        }
    }
    [[nodiscard]] bool IsEOF() const override { return overrun_; }
    [[nodiscard]] bool IsFailed() const override { return overrun_; }
    [[nodiscard]] bool finished() const { return !overrun_ && bytes_.empty(); }

private:
    std::span<const std::byte> bytes_;
    bool overrun_ = false;
};

[[nodiscard]] bool inRange(const Vec3& v) {
    return std::abs(v.x) <= kMaxCoordinate && std::abs(v.y) <= kMaxCoordinate &&
           std::abs(v.z) <= kMaxCoordinate; // False for NaN.
}

[[nodiscard]] Result<void> validatePoints(std::span<const Vec3> points) {
    if (!std::ranges::all_of(points, inRange)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("collider vertices must be finite and within {} m of the "
                                     "origin",
                                     kMaxCoordinate));
    }
    return {};
}

/// One placeholder per slot. The stream refers to materials by slot index, so load() can put the
/// surfaces of the current materials in their place.
[[nodiscard]] JPH::PhysicsMaterialList placeholders(std::uint32_t count) {
    JPH::PhysicsMaterialList list;
    for (std::uint32_t i = 0; i < count; ++i) {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): the intrusive Ref owns it.
        list.push_back(new JPH::PhysicsMaterial());
    }
    return list;
}

[[nodiscard]] std::vector<std::byte> save(const JPH::Shape& shape,
                                          const JPH::PhysicsMaterialList& slots) {
    ByteSink sink;
    sink.Write(static_cast<std::uint32_t>(slots.size()));
    JPH::Shape::ShapeToIDMap shapes;
    JPH::Shape::MaterialToIDMap materials;
    for (std::uint32_t i = 0; i < slots.size(); ++i) {
        materials[slots[i]] = i;
    }
    shape.SaveWithChildren(sink, shapes, materials);
    return std::move(sink.bytes);
}

/// The extent of a hull along its thinnest face normal.
[[nodiscard]] float thickness(const JPH::ConvexHullShape& hull) {
    float thinnest = std::numeric_limits<float>::infinity();
    for (const JPH::Plane& plane : hull.GetPlanes()) {
        float extent = 0.0F;
        for (JPH::uint i = 0; i < hull.GetNumPoints(); ++i) {
            extent = std::max(extent, -plane.SignedDistance(hull.GetPoint(i)));
        }
        thinnest = std::min(thinnest, extent);
    }
    return thinnest;
}

/// How far the farthest of `points` lies outside `hull`.
[[nodiscard]] float outside(const JPH::ConvexHullShape& hull, std::span<const Vec3> points) {
    float farthest = 0.0F;
    for (const Vec3& point : points) {
        const JPH::Vec3 local = toJolt(point) - hull.GetCenterOfMass();
        for (const JPH::Plane& plane : hull.GetPlanes()) {
            farthest = std::max(farthest, plane.SignedDistance(local));
        }
    }
    return farthest;
}

} // namespace

std::uint32_t colliderFormat() noexcept {
    // Shapes are single precision in every build and no build option changes their layout.
    return (JPH_VERSION_MAJOR * 0x10000U) + (JPH_VERSION_MINOR * 0x100U) + JPH_VERSION_PATCH;
}

Result<CookedCollider> cookMeshCollider(std::span<const Vec3> vertices,
                                        std::span<const std::uint32_t> indices,
                                        std::span<const std::uint32_t> slots,
                                        std::uint32_t slotCount) {
    initializeJolt();
    if (indices.size() != slots.size() * 3 || slotCount > kMaxColliderSlots ||
        std::ranges::any_of(indices, [&](std::uint32_t i) { return i >= vertices.size(); }) ||
        std::ranges::any_of(slots, [&](std::uint32_t s) { return s >= slotCount; })) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("a mesh collider needs a triangle list with one of at most {} "
                                     "material slots per triangle",
                                     kMaxColliderSlots));
    }
    if (auto valid = validatePoints(vertices); !valid) {
        return std::unexpected(valid.error());
    }
    JPH::TriangleList triangles;
    triangles.reserve(slots.size());
    for (std::size_t t = 0; t < slots.size(); ++t) {
        triangles.push_back(JPH::Triangle(toJolt(vertices[indices[t * 3]]),
                                          toJolt(vertices[indices[(t * 3) + 1]]),
                                          toJolt(vertices[indices[(t * 3) + 2]]), slots[t]));
    }
    const JPH::PhysicsMaterialList materials = placeholders(slotCount);
    const JPH::MeshShapeSettings settings(triangles, materials);
    if (settings.mIndexedTriangles.empty()) {
        return makeError(ErrorCode::InvalidArgument,
                         "a mesh collider has no triangle with an area");
    }
    const auto shape = shapeOrError(settings.Create());
    if (!shape) {
        return std::unexpected(shape.error());
    }
    return CookedCollider{.stream = save(**shape, materials)};
}

Result<CookedCollider> cookHullCollider(std::span<const HullSource> hulls,
                                        std::uint32_t slotCount) {
    initializeJolt();
    if (hulls.empty() || slotCount > kMaxColliderSlots ||
        std::ranges::any_of(hulls, [&](const HullSource& h) { return h.slot >= slotCount; })) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("a hull collider needs at least one hull, each with one of at "
                                     "most {} material slots",
                                     kMaxColliderSlots));
    }
    const JPH::PhysicsMaterialList materials = placeholders(slotCount);
    CookedCollider out;
    JPH::StaticCompoundShapeSettings compound;
    for (std::size_t h = 0; h < hulls.size(); ++h) {
        const std::vector<Vec3>& points = hulls[h].points;
        const auto fail = [h](std::string_view what) {
            return makeError(ErrorCode::InvalidArgument, std::format("hull {}: {}", h, what));
        };
        if (points.size() > kMaxHullPoints) {
            return fail(
                std::format("{} points, at most {} are allowed", points.size(), kMaxHullPoints));
        }
        if (auto valid = validatePoints(points); !valid) {
            return fail(valid.error().message);
        }
        JPH::Array<JPH::Vec3> joltPoints;
        joltPoints.reserve(points.size());
        for (const Vec3& point : points) {
            joltPoints.push_back(toJolt(point));
        }
        const JPH::ConvexHullShapeSettings settings(joltPoints, JPH::cDefaultConvexRadius,
                                                    materials[hulls[h].slot]);
        const auto shape = shapeOrError(settings.Create());
        if (!shape) {
            return fail(shape.error().message);
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast): what Create() returns.
        const auto& hull = static_cast<const JPH::ConvexHullShape&>(**shape);
        if (thickness(hull) < kMinHullThickness) {
            return fail(std::format("thinner than {} m", kMinHullThickness));
        }
        out.hullError = std::max(out.hullError, outside(hull, points));
        compound.AddShape(JPH::Vec3::sZero(), JPH::Quat::sIdentity(), *shape);
    }
    const auto shape = shapeOrError(compound.Create()); // The hull itself when there is only one.
    if (!shape) {
        return std::unexpected(shape.error());
    }
    out.stream = save(**shape, materials);
    return out;
}

Result<Collider> Collider::load(std::span<const std::byte> stream,
                                std::span<const std::optional<Surface>> slots) {
    initializeJolt();
    ByteSource source(stream);
    std::uint32_t slotCount = 0;
    source.Read(slotCount);
    if (source.IsFailed() || slotCount != slots.size()) {
        return makeError(ErrorCode::InvalidArgument,
                         "a collider stream does not match its material slots");
    }
    JPH::Shape::IDToMaterialMap materials;
    for (const std::optional<Surface>& surface : slots) {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): the intrusive Ref owns it.
        materials.push_back(new SurfaceMaterial(surface));
    }
    JPH::Shape::IDToShapeMap shapes;
    const auto shape = JPH::Shape::sRestoreWithChildren(source, shapes, materials);
    if (shape.HasError()) {
        return makeError(ErrorCode::InvalidArgument, std::string(shape.GetError()));
    }
    if (!source.finished()) {
        return makeError(ErrorCode::InvalidArgument, "a collider stream has trailing bytes");
    }
    return Collider(std::make_unique<Impl>(Impl{.shape = shape.Get().GetPtr()}));
}

Collider::Collider(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Collider::Collider(Collider&& other) noexcept = default;
Collider& Collider::operator=(Collider&& other) noexcept = default;
Collider::~Collider() = default;

bool Collider::isMesh() const noexcept {
    return impl_->shape->MustBeStatic(); // Jolt's name for shapes without a volume.
}

Vec3 Collider::boundsMin() const noexcept {
    return fromJolt(impl_->shape->GetLocalBounds().mMin + impl_->shape->GetCenterOfMass());
}

Vec3 Collider::boundsMax() const noexcept {
    return fromJolt(impl_->shape->GetLocalBounds().mMax + impl_->shape->GetCenterOfMass());
}

} // namespace kagami::physics

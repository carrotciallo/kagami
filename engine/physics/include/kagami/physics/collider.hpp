// SPDX-License-Identifier: Apache-2.0
#pragma once

// Cooked colliders (docs/physics.md §3): triangle meshes and convex hulls built offline into the
// physics engine's own binary stream, and loaded once as immutable shapes that any number of
// bodies and worlds share.

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/math.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace kagami::physics {

/// The most material slots of one collider.
inline constexpr std::uint32_t kMaxColliderSlots = 32;
/// The most source points of one hull.
inline constexpr std::size_t kMaxHullPoints = 65536;

/// Identifies the encoding of cooked streams. A stream loads only where this value equals the one
/// it was cooked with.
[[nodiscard]] std::uint32_t colliderFormat() noexcept;

struct CookedCollider {
    std::vector<std::byte> stream;
    /// How far a source point lies outside its hull, meters: above the build tolerance (1 mm) only
    /// when a hull reached the vertex limit (256). 0 for meshes.
    float hullError = 0.0F;
};

/// Cooks a triangle list (counter-clockwise front faces; one-sided). `slots` holds the material
/// slot of each triangle, below `slotCount`. Vertices closer than 0.1 mm are joined, so that edges
/// between coplanar triangles are recognized as interior; degenerate and duplicate triangles are
/// dropped. Fails on bad input or when no triangle is left.
[[nodiscard]] Result<CookedCollider> cookMeshCollider(std::span<const Vec3> vertices,
                                                      std::span<const std::uint32_t> indices,
                                                      std::span<const std::uint32_t> slots,
                                                      std::uint32_t slotCount);

/// The points a convex hull encloses, and the material slot of its surface.
struct HullSource {
    std::vector<Vec3> points;
    std::uint32_t slot = 0;
};
/// Cooks one convex hull per entry of `hulls` (at least one). Fails when the points of a hull are
/// closer to a plane than 1 mm or exceed kMaxHullPoints.
[[nodiscard]] Result<CookedCollider> cookHullCollider(std::span<const HullSource> hulls,
                                                      std::uint32_t slotCount);

struct Surface {
    float friction = 0.5F;
    float restitution = 0.0F;
    Guid material; ///< Names the surface in contact events; null is none.
};

/// A loaded collider. Immutable; the bodies made from it share ownership of its shape.
class Collider {
public:
    /// `stream` is trusted: it must be a CookedCollider::stream of the same colliderFormat() whose
    /// bytes were checked against a hash. Each entry of `slots` is the surface of a material slot;
    /// without one, contacts use the friction and restitution of the body. Fails unless `slots`
    /// has the slot count of the cook.
    [[nodiscard]] static Result<Collider> load(std::span<const std::byte> stream,
                                               std::span<const std::optional<Surface>> slots);

    Collider(Collider&& other) noexcept;
    Collider& operator=(Collider&& other) noexcept;
    Collider(const Collider&) = delete;
    Collider& operator=(const Collider&) = delete;
    ~Collider();

    /// Whether it consists of triangles: a surface without a volume, for static and kinematic
    /// solid bodies only.
    [[nodiscard]] bool isMesh() const noexcept;
    [[nodiscard]] Vec3 boundsMin() const noexcept;
    [[nodiscard]] Vec3 boundsMax() const noexcept;

    struct Impl;
    [[nodiscard]] const Impl& impl() const noexcept { return *impl_; }

private:
    explicit Collider(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::physics

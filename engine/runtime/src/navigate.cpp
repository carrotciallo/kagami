// SPDX-License-Identifier: Apache-2.0
#include "navigate.hpp"

#include "physics_sync.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/binary_io.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/core/log.hpp>
#include <kagami/runtime/simulation_library.hpp>

#include <algorithm>
#include <cmath>
#include <span>
#include <utility>

namespace kagami::runtime {
namespace {

/// Tiles that no mesh uses are dropped when all of them take more than this, bytes.
constexpr std::size_t kMaxUnusedTiles = std::size_t{64} << 20U;

[[nodiscard]] Vec3 narrow(const Vec3d& v) noexcept {
    return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)};
}

[[nodiscard]] navigation::Settings settingsOf(const Navigation& navigation) noexcept {
    return {.min = navigation.boundsMin,
            .size = narrow(navigation.boundsMax - navigation.boundsMin),
            .agentRadius = navigation.agentRadius,
            .agentHeight = navigation.agentHeight,
            .maxClimb = navigation.maxClimb,
            .maxSlope = navigation.maxSlope,
            .cellSize = navigation.cellSize};
}

void write(BinaryWriter& out, const Hash128& hash) {
    out.u64(hash.high);
    out.u64(hash.low);
}
void write(BinaryWriter& out, const Vec3& v) {
    out.f32(v.x);
    out.f32(v.y);
    out.f32(v.z);
}
void write(BinaryWriter& out, const Vec3d& v) {
    out.f64(v.x);
    out.f64(v.y);
    out.f64(v.z);
}
void write(BinaryWriter& out, const Quat& q) {
    out.f32(q.x);
    out.f32(q.y);
    out.f32(q.z);
    out.f32(q.w);
}

[[nodiscard]] bool overlap(const navigation::Box& a, const navigation::Box& b) noexcept {
    return a.min.x <= b.max.x && a.max.x >= b.min.x && a.min.y <= b.max.y && a.max.y >= b.min.y &&
           a.min.z <= b.max.z && a.max.z >= b.min.z;
}

/// The direction of the local +X of `rotation` in X and Z.
[[nodiscard]] Vec2 headingOf(const Quat& rotation) noexcept {
    const Vec3 x = rotate(rotation, {1.0F, 0.0F, 0.0F});
    const float length = std::sqrt((x.x * x.x) + (x.z * x.z));
    return length > 1e-3F ? Vec2{x.x / length, x.z / length} : Vec2{1.0F, 0.0F};
}

} // namespace

Result<void> validateNavigation(const Navigation& navigation) {
    if (!inWorld(navigation.boundsMin) || !inWorld(navigation.boundsMax) || navigation.active > 1 ||
        (navigation.collidesWith & ~physics::kAllGroups) != 0) {
        return makeError(ErrorCode::InvalidArgument,
                         "a Navigation has bounds within 1e9 m, active 0 or 1 and collision "
                         "groups of bits 0 to 14");
    }
    return navigation::validate(settingsOf(navigation));
}

Result<void> validateNavBlocker(const NavBlocker& blocker) {
    const auto size = [](float value) { return value > 0.0F && value <= 1e4F; }; // Not NaN.
    if (!size(blocker.halfExtents.x) || !size(blocker.halfExtents.y) ||
        !size(blocker.halfExtents.z) || blocker.active > 1) {
        return makeError(ErrorCode::InvalidArgument,
                         "a NavBlocker has halfExtents in (0, 10000] m and active 0 or 1");
    }
    return {};
}

Result<void> validateNavAgent(const NavAgent& agent) {
    if (!inWorld(agent.goal) || !inWorld(agent.corner) || !inWorld(agent.planned) ||
        !(agent.speed >= 0.0F) || !(agent.speed <= 1000.0F) || !(agent.stopDistance >= 0.0F) ||
        !(agent.stopDistance <= 1e4F) || agent.active > 1 || agent.last > 1) {
        return makeError(ErrorCode::InvalidArgument,
                         "a NavAgent has places within 1e9 m, speed in [0, 1000] m/s, "
                         "stopDistance in [0, 10000] m, and active and last 0 or 1");
    }
    return {};
}

/// What the mesh is made of, in an order that does not depend on ids: Recast merges what overlaps
/// in the order it gets it.
struct Navigator::Sources {
    struct Body {
        Hash128 key;
        physics::BodyId id;
        navigation::Box box;
    };
    struct Blocker {
        Hash128 key;
        navigation::Blocker shape;
        navigation::Box box;
    };
    navigation::Settings settings;
    std::vector<Body> bodies;
    std::vector<Blocker> blockers;

    void addBodies(const Registry& registry, const EntityPhysics& physics, std::uint32_t groups);
    void addBlockers(const Registry& registry);
    [[nodiscard]] navigation::Box relative(const Vec3d& min, const Vec3d& max) const noexcept {
        return {.min = narrow(min - settings.min), .max = narrow(max - settings.min)};
    }
};

void Navigator::Sources::addBodies(const Registry& registry, const EntityPhysics& physics,
                                   std::uint32_t groups) {
    BinaryWriter key;
    registry.each<const RigidBody>([&](Entity entity, const RigidBody& body) {
        if (body.motion != MotionType::Static || body.role != BodyRole::Solid ||
            (body.groups & groups) == 0) {
            return;
        }
        const physics::BodyId id = bodyOf(physics, entity);
        const physics::Bounds bounds = physics.world.bodyBounds(id);
        key.clear();
        key.u32(static_cast<std::uint32_t>(body.shape));
        switch (body.shape) {
        case ShapeKind::Box:
            write(key, body.halfExtents);
            break;
        case ShapeKind::Sphere:
            key.f32(body.radius);
            break;
        case ShapeKind::Capsule:
            key.f32(body.radius);
            key.f32(body.halfHeight);
            break;
        case ShapeKind::Collider:
            write(key, physics.library->contentHash(body.collider));
            write(key, body.shapeScale);
            break;
        }
        write(key, body.offset);
        write(key, body.offsetRotation);
        const physics::Pose pose = physics.world.bodyState(id).pose;
        write(key, pose.position);
        write(key, pose.rotation);
        bodies.push_back(
            {.key = hash128(key.view()), .id = id, .box = relative(bounds.min, bounds.max)});
    });
    std::ranges::sort(bodies, {}, &Body::key);
}

void Navigator::Sources::addBlockers(const Registry& registry) {
    BinaryWriter key;
    registry.each<const NavBlocker, const Transform>(
        [&](Entity, const NavBlocker& blocker, const Transform& transform) {
            if (blocker.active == 0) {
                return;
            }
            const Vec3& half = blocker.halfExtents;
            const navigation::Blocker shape{.center = narrow(transform.position - settings.min),
                                            .halfExtents = half,
                                            .axis = headingOf(transform.rotation)};
            key.clear();
            write(key, transform.position);
            write(key, half);
            key.f32(shape.axis.x);
            key.f32(shape.axis.y);
            // Whatever its heading; the agent touches it from this far away.
            const float side = std::sqrt((half.x * half.x) + (half.z * half.z));
            const Vec3 reach{side + settings.cellSize, half.y + settings.agentHeight,
                             side + settings.cellSize};
            blockers.push_back({.key = hash128(key.view()),
                                .shape = shape,
                                .box = {.min = shape.center - reach, .max = shape.center + reach}});
        });
    std::ranges::sort(blockers, {}, &Blocker::key);
}

const std::vector<std::byte>* Navigator::find(const EntityPhysics& physics,
                                              const Hash128& key) const {
    if (const auto it = built_.find(key); it != built_.end()) {
        return &it->second;
    }
    return physics.library != nullptr ? physics.library->findNavTile(key) : nullptr;
}

const navigation::Navmesh* Navigator::update(const Registry& registry,
                                             const EntityPhysics& physics) {
    const auto& navigation = registry.resource<Navigation>();
    if (navigation.active == 0) {
        return nullptr;
    }
    Sources sources{.settings = settingsOf(navigation), .bodies = {}, .blockers = {}};
    sources.addBlockers(registry);
    BinaryWriter common;
    common.u32(navigation::kTileVersion);
    write(common, navigation);
    BinaryWriter state;
    state.bytes(common.view());
    state.u64(physics.staticEdits);
    for (const Sources::Blocker& blocker : sources.blockers) {
        write(state, blocker.key);
    }
    const Hash128 now = hash128(state.view());
    if (state_ == now) {
        return mesh_ ? &*mesh_ : nullptr;
    }
    state_ = now;
    sources.addBodies(registry, physics, navigation.collidesWith);

    const navigation::TileCounts counts = navigation::tileCounts(sources.settings);
    std::vector<Slot> grid(std::size_t{counts.x} * counts.z);
    const float tile = sources.settings.cellSize * static_cast<float>(navigation::kTileCells);
    // And a cell for rounding; overlap() decides.
    const float border =
        sources.settings.cellSize - navigation::tileReach(sources.settings, 0, 0).min.x;
    // The tiles whose reach `box` may overlap.
    const auto each = [&](const navigation::Box& box, auto&& add) {
        const auto range = [&](float min, float max, std::uint32_t count) {
            const auto last = static_cast<float>(count - 1);
            const auto index = [&](float at) {
                return static_cast<std::uint32_t>(std::clamp(std::floor(at / tile), 0.0F, last));
            };
            return std::pair{index(min - border), index(max + border)};
        };
        const auto [x0, x1] = range(box.min.x, box.max.x, counts.x);
        const auto [z0, z1] = range(box.min.z, box.max.z, counts.z);
        for (std::uint32_t z = z0; z <= z1; ++z) {
            for (std::uint32_t x = x0; x <= x1; ++x) {
                if (overlap(box, navigation::tileReach(sources.settings, x, z))) {
                    add(grid[(std::size_t{z} * counts.x) + x]);
                }
            }
        }
    };
    for (std::uint32_t i = 0; i < sources.bodies.size(); ++i) {
        each(sources.bodies[i].box, [i](Slot& slot) { slot.bodies.push_back(i); });
    }
    for (std::uint32_t i = 0; i < sources.blockers.size(); ++i) {
        each(sources.blockers[i].box, [i](Slot& slot) { slot.blockers.push_back(i); });
    }
    slots_.clear();
    for (std::uint32_t i = 0; i < grid.size(); ++i) {
        Slot& slot = grid[i];
        if (slot.bodies.empty()) {
            continue; // Nothing to stand on.
        }
        slot.x = i % counts.x;
        slot.z = i / counts.x;
        BinaryWriter key;
        key.bytes(common.view());
        key.u32(slot.x);
        key.u32(slot.z);
        key.u32(static_cast<std::uint32_t>(slot.bodies.size()));
        for (const std::uint32_t body : slot.bodies) {
            write(key, sources.bodies[body].key);
        }
        for (const std::uint32_t blocker : slot.blockers) {
            write(key, sources.blockers[blocker].key);
        }
        slot.key = hash128(key.view());
        slots_.push_back(std::move(slot));
    }
    build(physics, sources);

    return assemble(physics, sources.settings);
}

const navigation::Navmesh* Navigator::assemble(const EntityPhysics& physics,
                                               const navigation::Settings& settings) {
    std::vector<navigation::Tile> tiles;
    for (const Slot& slot : slots_) {
        const std::vector<std::byte>* data = find(physics, slot.key);
        KAGAMI_ASSERT(data != nullptr, "a navigation tile was not built");
        if (!data->empty()) {
            tiles.push_back({.x = slot.x, .z = slot.z, .data = *data});
        }
    }
    auto mesh = navigation::Navmesh::create(settings, tiles);
    if (!mesh) {
        logError("navigation: {}", mesh.error().message);
        mesh_.reset();
        return nullptr;
    }
    return &mesh_.emplace(std::move(*mesh));
}

void Navigator::build(const EntityPhysics& physics, const Sources& sources) {
    std::vector<const Slot*> missing;
    std::vector<Hash128> used;
    for (const Slot& slot : slots_) {
        used.push_back(slot.key);
        if (find(physics, slot.key) == nullptr) {
            missing.push_back(&slot);
        }
    }
    std::vector<std::vector<std::byte>> tiles(missing.size());
    const auto buildRange = [&](std::uint32_t begin, std::uint32_t end) {
        physics::Triangles triangles;
        std::vector<navigation::Part> parts;
        std::vector<navigation::Blocker> blockers;
        for (std::uint32_t i = begin; i < end; ++i) {
            const Slot& slot = *missing[i];
            const navigation::Settings& settings = sources.settings;
            const navigation::Box reach = navigation::tileReach(settings, slot.x, slot.z);
            const auto world = [&settings](const Vec3& v) {
                return settings.min + Vec3d{v.x, v.y, v.z};
            };
            triangles.vertices.clear();
            triangles.parts.clear();
            for (const std::uint32_t body : slot.bodies) {
                physics.world.appendTriangles(sources.bodies[body].id,
                                              {.min = world(reach.min), .max = world(reach.max)},
                                              settings.min, triangles);
            }
            parts.clear();
            for (const physics::Triangles::Part& part : triangles.parts) {
                parts.push_back({.firstVertex = part.firstVertex,
                                 .vertexCount = part.vertexCount,
                                 .solid = part.convex});
            }
            blockers.clear();
            for (const std::uint32_t blocker : slot.blockers) {
                blockers.push_back(sources.blockers[blocker].shape);
            }
            auto tile = navigation::buildTile(settings, slot.x, slot.z,
                                              {triangles.vertices, parts, blockers});
            if (tile) {
                tiles[i] = std::move(*tile);
            } else {
                logError("navigation tile ({}, {}): {}", slot.x, slot.z, tile.error().message);
            }
        }
    };
    const auto count = static_cast<std::uint32_t>(missing.size());
    if (jobs_ != nullptr) {
        jobs_->parallelFor(count, 1, buildRange);
    } else {
        buildRange(0, count);
    }

    std::size_t bytes = 0;
    for (const auto& [key, tile] : built_) {
        bytes += tile.size();
    }
    if (bytes > kMaxUnusedTiles) {
        std::ranges::sort(used);
        std::erase_if(built_, [&used](const auto& tile) {
            return !std::ranges::binary_search(used, tile.first);
        });
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        built_.emplace(missing[i]->key, std::move(tiles[i]));
    }
}

std::optional<navigation::Path> Navigator::findPath(const Registry& registry,
                                                    const EntityPhysics& physics, const Vec3d& from,
                                                    const Vec3d& to) {
    const navigation::Navmesh* mesh = update(registry, physics);
    return mesh != nullptr ? mesh->findPath(from, to) : std::nullopt;
}

NavTiles Navigator::tiles(const Registry& registry, const EntityPhysics& physics) {
    NavTiles out;
    if (update(registry, physics) != nullptr) {
        for (const Slot& slot : slots_) {
            out.emplace(slot.key, *find(physics, slot.key));
        }
    }
    return out;
}

std::vector<std::array<Vec3d, 2>> Navigator::edges(const Registry& registry,
                                                   const EntityPhysics& physics) {
    const navigation::Navmesh* mesh = update(registry, physics);
    return mesh != nullptr ? mesh->edges() : std::vector<std::array<Vec3d, 2>>{};
}

void NavigatorDeleter::operator()(Navigator* navigator) const noexcept {
    delete navigator; // NOLINT(cppcoreguidelines-owning-memory): of World::navigator_.
}

} // namespace kagami::runtime

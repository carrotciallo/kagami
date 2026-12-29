// SPDX-License-Identifier: Apache-2.0
// Paths over tiles, with Detour.
#include <kagami/navigation/navmesh.hpp>

#include <DetourAlloc.h>
#include <DetourCommon.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <utility>

namespace kagami::navigation {
namespace {

/// What a search may visit, and the longest path, in polygons. A path that needs more ends on its
/// way, like one that does not lead to the goal.
constexpr int kMaxNodes = 8192;
constexpr int kMaxPolygons = 1024;

struct MeshDeleter {
    void operator()(dtNavMesh* mesh) const noexcept { dtFreeNavMesh(mesh); }
};
struct QueryDeleter {
    void operator()(dtNavMeshQuery* query) const noexcept { dtFreeNavMeshQuery(query); }
};

[[nodiscard]] Vec3 narrow(const Vec3d& v) noexcept {
    return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)};
}

/// Whether the header fits the tile and its place. Detour believes what it says about sizes.
[[nodiscard]] bool plausible(const Tile& tile) noexcept {
    dtMeshHeader header{};
    if (tile.data.size() < sizeof(header) || !std::in_range<int>(tile.data.size())) {
        return false;
    }
    std::memcpy(&header, tile.data.data(), sizeof(header));
    const std::array<std::pair<int, std::size_t>, 6> sections{{
        {header.vertCount, 3 * sizeof(float)},
        {header.polyCount, sizeof(dtPoly)},
        {header.maxLinkCount, sizeof(dtLink)},
        {header.detailMeshCount, sizeof(dtPolyDetail)},
        {header.detailVertCount, 3 * sizeof(float)},
        {header.detailTriCount, std::size_t{4}},
    }};
    const auto aligned = [](std::size_t bytes) { return (bytes + 7) & ~std::size_t{7}; };
    std::size_t size = aligned(sizeof(header));
    for (const auto& [count, each] : sections) {
        if (count < 0) {
            return false;
        }
        size += aligned(static_cast<std::size_t>(count) * each);
    }
    return size == tile.data.size() && header.polyCount > 0 && header.maxLinkCount > 0 &&
           header.bvNodeCount == 0 && header.offMeshConCount == 0 &&
           std::cmp_equal(header.x, tile.x) && std::cmp_equal(header.y, tile.z) &&
           header.layer == 0;
}

} // namespace

struct Navmesh::Impl {
    Settings settings;
    /// Of all tiles; Detour links its tiles in place. A 16 byte aligned block each.
    struct alignas(16) Block {
        std::array<std::byte, 16> bytes;
    };
    std::vector<Block> data;
    std::unique_ptr<dtNavMesh, MeshDeleter> mesh{dtAllocNavMesh()};
    std::unique_ptr<dtNavMeshQuery, QueryDeleter> query{dtAllocNavMeshQuery()};
    dtQueryFilter filter;
    // Scratch.
    std::array<dtPolyRef, kMaxPolygons> path{};
    std::array<Vec3, kMaxPolygons> corners{};

    struct Place {
        dtPolyRef polygon = 0;
        Vec3 point;
    };
    [[nodiscard]] Place nearest(const Vec3d& at) const {
        const float side = kReach + settings.agentRadius;
        // Detour finds tiles by integers, which places far away would overflow.
        const TileCounts counts = tileCounts(settings);
        const double tile = static_cast<double>(settings.cellSize) * kTileCells;
        if (!(at.x >= -side) || !(at.x <= (counts.x * tile) + side) || !(at.z >= -side) ||
            !(at.z <= (counts.z * tile) + side) || !(at.y >= -settings.agentHeight) ||
            !(at.y <= static_cast<double>(settings.size.y) + settings.agentHeight)) {
            return {};
        }
        const Vec3 point = narrow(at);
        const Vec3 reach{side, settings.agentHeight, side};
        Place place;
        if (dtStatusFailed(query->findNearestPoly(&point.x, &reach.x, &filter, &place.polygon,
                                                  &place.point.x))) {
            return {};
        }
        // Detour takes the polygons whose boxes are in reach, not their nearest points.
        const Vec3 way = place.point - point;
        const bool near = (way.x * way.x) + (way.z * way.z) <= side * side &&
                          std::abs(way.y) <= settings.agentHeight;
        return near ? place : Place{};
    }
};

Navmesh::Navmesh(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Navmesh::Navmesh(Navmesh&& other) noexcept = default;
Navmesh& Navmesh::operator=(Navmesh&& other) noexcept = default;
Navmesh::~Navmesh() = default;

Result<Navmesh> Navmesh::create(const Settings& settings, std::span<const Tile> tiles) {
    auto impl = std::make_unique<Impl>();
    impl->settings = settings;
    const auto blocks = [](std::size_t bytes) {
        return (bytes + sizeof(Impl::Block) - 1) / sizeof(Impl::Block);
    };
    std::size_t total = 0;
    for (const Tile& tile : tiles) {
        total += blocks(tile.data.size());
    }
    impl->data.resize(total);

    dtNavMeshParams params{};
    params.tileWidth = settings.cellSize * static_cast<float>(kTileCells);
    params.tileHeight = params.tileWidth;
    params.maxTiles = static_cast<int>(std::max<std::size_t>(tiles.size(), 1));
    params.maxPolys = static_cast<int>(1U << DT_POLY_BITS);
    if (impl->mesh == nullptr || impl->query == nullptr ||
        dtStatusFailed(impl->mesh->init(&params)) ||
        dtStatusFailed(impl->query->init(impl->mesh.get(), kMaxNodes))) {
        return makeError(ErrorCode::OutOfMemory, "no memory for the navigation mesh");
    }
    std::size_t next = 0;
    for (const Tile& tile : tiles) {
        if (!plausible(tile)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("navigation tile ({}, {}) is damaged", tile.x, tile.z));
        }
        // Detour takes bytes, whose first ones are its header.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        auto* data = reinterpret_cast<unsigned char*>(&impl->data[next]);
        next += blocks(tile.data.size());
        std::memcpy(data, tile.data.data(), tile.data.size());
        if (dtStatusFailed(
                impl->mesh->addTile(data, static_cast<int>(tile.data.size()), 0, 0, nullptr))) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("navigation tile ({}, {}) is damaged", tile.x, tile.z));
        }
    }
    return Navmesh(std::move(impl));
}

std::optional<Path> Navmesh::findPath(const Vec3d& from, const Vec3d& to) const {
    Impl& impl = *impl_;
    const Impl::Place start = impl.nearest(from - impl.settings.min);
    const Impl::Place goal = impl.nearest(to - impl.settings.min);
    if (start.polygon == 0 || goal.polygon == 0) {
        return std::nullopt;
    }
    int polygons = 0;
    if (dtStatusFailed(impl.query->findPath(start.polygon, goal.polygon, &start.point.x,
                                            &goal.point.x, &impl.filter, impl.path.data(),
                                            &polygons, kMaxPolygons)) ||
        polygons == 0) {
        return std::nullopt;
    }
    Path path;
    path.reached = impl.path[static_cast<std::size_t>(polygons - 1)] == goal.polygon;
    Vec3 end = goal.point;
    if (!path.reached) {
        impl.query->closestPointOnPoly(impl.path[static_cast<std::size_t>(polygons - 1)],
                                       &goal.point.x, &end.x, nullptr);
    }
    int corners = 0;
    if (dtStatusFailed(impl.query->findStraightPath(&start.point.x, &end.x, impl.path.data(),
                                                    polygons, &impl.corners.front().x, nullptr,
                                                    nullptr, &corners, kMaxPolygons))) {
        return std::nullopt;
    }
    const auto world = [&impl](const Vec3& point) {
        return impl.settings.min + Vec3d{point.x, point.y, point.z};
    };
    // The first corner is the start.
    for (int i = 1; i < corners; ++i) {
        path.points.push_back(world(impl.corners[static_cast<std::size_t>(i)]));
    }
    if (path.points.empty()) {
        path.points.push_back(world(end));
    }
    return path;
}

std::vector<std::array<Vec3d, 2>> Navmesh::edges() const {
    std::vector<std::array<Vec3d, 2>> out;
    const dtNavMesh& mesh = *impl_->mesh;
    for (int i = 0; i < mesh.getMaxTiles(); ++i) {
        const dtMeshTile* tile = mesh.getTile(i);
        if (tile->header == nullptr) {
            continue;
        }
        const std::span vertices(tile->verts,
                                 static_cast<std::size_t>(tile->header->vertCount) * 3);
        const auto at = [&](std::uint16_t vertex) {
            const auto v = vertices.subspan(std::size_t{vertex} * 3, 3);
            return impl_->settings.min + Vec3d{v[0], v[1], v[2]};
        };
        for (const dtPoly& polygon :
             std::span(tile->polys, static_cast<std::size_t>(tile->header->polyCount))) {
            const std::span corners(std::begin(polygon.verts), polygon.vertCount);
            for (std::size_t c = 0; c < corners.size(); ++c) {
                out.push_back({at(corners[c]), at(corners[(c + 1) % corners.size()])});
            }
        }
    }
    return out;
}

} // namespace kagami::navigation

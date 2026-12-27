// SPDX-License-Identifier: Apache-2.0
// Tiles from triangles, with Recast.
#include <kagami/navigation/navmesh.hpp>

#include <DetourAlloc.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>
#include <Recast.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <iterator>
#include <memory>
#include <numbers>
#include <span>
#include <string>
#include <utility>

namespace kagami::navigation {
namespace {

/// Recast keeps heights of spans in 13 bits.
constexpr float kMaxLayers = 8191.0F;
constexpr float kMaxRadiusCells = 32.0F;
/// Recast keeps the free height above a span in 8 bits, and compares the part that two neighbors
/// share with the height of the agent.
constexpr int kMaxAgentLayers = 255;
/// Regions with fewer cells that touch no other tile are left out.
constexpr int kMinRegionCells = 16;
/// How far the outline may leave the cells, in cells.
constexpr float kMaxOutlineError = 1.3F;
/// The distance between samples of the height, in cells, and its error, in layers.
constexpr float kDetailDistance = 6.0F;
constexpr float kDetailError = 1.0F;
/// Rounds down sizes that are a whole number of cells but for the rounding of their quotient.
constexpr float kSlack = 1e-3F;

struct Voxels {
    float size;   ///< In X and Z, m.
    float height; ///< In Y, m.
    int agentHeight;
    int agentClimb;
    int agentRadius;
    int border; ///< Around a tile.
    int side;   ///< Of a tile with its border.
};

[[nodiscard]] int cellsUp(float length, float cell) noexcept {
    return static_cast<int>(std::ceil((length / cell) - kSlack));
}

[[nodiscard]] Voxels voxelsOf(const Settings& settings) noexcept {
    const float height = settings.cellSize * 0.5F;
    const int radius = cellsUp(settings.agentRadius, settings.cellSize);
    const int border = radius + 3; // As Recast advises.
    return {.size = settings.cellSize,
            .height = height,
            .agentHeight = cellsUp(settings.agentHeight, height),
            .agentClimb = static_cast<int>((settings.maxClimb / height) + kSlack),
            .agentRadius = radius,
            .border = border,
            .side = static_cast<int>(kTileCells) + (2 * border)};
}

/// cos(x) for x in [0, pi/2]: the one of the C library differs between platforms.
[[nodiscard]] float cosine(float x) noexcept {
    const double square = static_cast<double>(x) * x;
    double sum = 0.0;
    for (int n = 10; n > 0; --n) {
        sum = (1.0 + sum) * -square / static_cast<double>((2 * n) * ((2 * n) - 1));
    }
    return static_cast<float>(1.0 + sum);
}

/// Keeps the last error for the caller.
class Context final : public rcContext {
public:
    Context() : rcContext(false) { enableLog(true); }
    [[nodiscard]] std::unexpected<Error> error(std::string_view step) const {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("navigation tile: {} failed{}{}", step,
                                     message_.empty() ? "" : ": ", message_));
    }

protected:
    void doLog(rcLogCategory category, const char* message, int length) override {
        if (category == RC_LOG_ERROR) {
            message_.assign(message, static_cast<std::size_t>(length));
        }
    }

private:
    std::string message_;
};

template <auto Free>
struct Deleter {
    template <typename T>
    void operator()(T* object) const noexcept {
        Free(object);
    }
};
using Heightfield = std::unique_ptr<rcHeightfield, Deleter<rcFreeHeightField>>;
using CompactHeightfield = std::unique_ptr<rcCompactHeightfield, Deleter<rcFreeCompactHeightfield>>;
using ContourSet = std::unique_ptr<rcContourSet, Deleter<rcFreeContourSet>>;
using PolyMesh = std::unique_ptr<rcPolyMesh, Deleter<rcFreePolyMesh>>;
using PolyMeshDetail = std::unique_ptr<rcPolyMeshDetail, Deleter<rcFreePolyMeshDetail>>;

/// The lowest span of each column.
[[nodiscard]] std::span<rcSpan* const> columns(const rcHeightfield& field) {
    return {field.spans,
            static_cast<std::size_t>(field.width) * static_cast<std::size_t>(field.height)};
}

/// Null for an empty column.
[[nodiscard]] const rcSpan* highestOf(const rcHeightfield& field, int column) {
    const rcSpan* span = columns(field)[static_cast<std::size_t>(column)];
    while (span != nullptr && span->next != nullptr) {
        span = span->next;
    }
    return span;
}

/// Rasterizes the parts of one tile into `solid`.
class Rasterizer {
public:
    Rasterizer(Context& context, const Settings& settings, const Voxels& voxels, const Box& reach)
        : context_(&context), voxels_(voxels), reach_(reach), minUp_(cosine(settings.maxSlope)),
          solid_(field()) {}

    [[nodiscard]] bool add(std::span<const Vec3> vertices, bool solid) {
        return solid_ != nullptr && (solid ? addSolid(vertices) : addSurface(vertices));
    }
    [[nodiscard]] rcHeightfield* result() const noexcept { return solid_.get(); }

private:
    [[nodiscard]] Heightfield field() const {
        Heightfield made(rcAllocHeightfield());
        if (made != nullptr &&
            !rcCreateHeightfield(context_, *made, voxels_.side, voxels_.side, &reach_.min.x,
                                 &reach_.max.x, voxels_.size, voxels_.height)) {
            made.reset();
        }
        return made;
    }

    // Return the active column spans to this field's own Recast pool; keep the scratch for the next
    // solid.
    static void clearField(rcHeightfield& field) {
        const auto size =
            static_cast<std::size_t>(field.width) * static_cast<std::size_t>(field.height);
        for (rcSpan*& stack : std::span(field.spans, size)) {
            while (stack != nullptr) {
                rcSpan* span = stack;
                stack = stack->next;
                span->next = field.freelist;
                field.freelist = span;
            }
        }
    }

    /// The triangles that look up or down (or, for 0, all of them, pressed flat), into `field`.
    [[nodiscard]] bool raster(std::span<const Vec3> vertices, int facing, rcHeightfield& field) {
        chosen_.clear();
        areas_.clear();
        for (std::size_t i = 0; i + 2 < vertices.size(); i += 3) {
            const Vec3& a = vertices[i];
            const Vec3& b = vertices[i + 1];
            const Vec3& c = vertices[i + 2];
            const Vec3 normal = cross(b - a, c - a);
            if (facing == 0) {
                for (const Vec3& v : {a, b, c}) {
                    chosen_.push_back({v.x, 0.0F, v.z});
                }
            } else if (normal.y * static_cast<float>(facing) > 0.0F) {
                chosen_.insert(chosen_.end(), {a, b, c});
            } else {
                continue;
            }
            areas_.push_back(normal.y > minUp_ * length(normal) ? RC_WALKABLE_AREA : RC_NULL_AREA);
        }
        return areas_.empty() ||
               rcRasterizeTriangles(context_, &chosen_.front().x, areas_.data(),
                                    static_cast<int>(areas_.size()), field, voxels_.agentClimb);
    }

    [[nodiscard]] bool addSurface(std::span<const Vec3> vertices) {
        areas_.clear();
        for (std::size_t i = 0; i + 2 < vertices.size(); i += 3) {
            const Vec3 normal = cross(vertices[i + 1] - vertices[i], vertices[i + 2] - vertices[i]);
            areas_.push_back(normal.y > minUp_ * length(normal) ? RC_WALKABLE_AREA : RC_NULL_AREA);
        }
        return areas_.empty() ||
               rcRasterizeTriangles(context_, &vertices.front().x, areas_.data(),
                                    static_cast<int>(areas_.size()), *solid_, voxels_.agentClimb);
    }

    /// Whether the convex body fills the whole height of the field over the center of the column,
    /// which has none of its surfaces.
    [[nodiscard]] bool fills(std::span<const Vec3> vertices, int column) const {
        const int cellX = column % voxels_.side;
        const int cellZ = column / voxels_.side;
        const float x = reach_.min.x + ((static_cast<float>(cellX) + 0.5F) * voxels_.size);
        const float z = reach_.min.z + ((static_cast<float>(cellZ) + 0.5F) * voxels_.size);
        for (std::size_t i = 0; i + 2 < vertices.size(); i += 3) {
            const Vec3& a = vertices[i];
            const Vec3 normal = cross(vertices[i + 1] - a, vertices[i + 2] - a);
            if (normal.y == 0.0F) {
                continue;
            }
            const float y = a.y - (((normal.x * (x - a.x)) + (normal.z * (z - a.z))) / normal.y);
            if (normal.y > 0.0F ? y <= 0.0F : y >= reach_.max.y) {
                return false;
            }
        }
        return true;
    }

    /// Fills the body from its underside to its top: Recast knows surfaces only, and would let an
    /// agent walk on the ground inside a house-high block. Where the body leaves the field, there
    /// is no underside or top to find.
    [[nodiscard]] bool addSolid(std::span<const Vec3> vertices) {
        const auto [lowest, highest] = std::ranges::minmax(vertices, {}, &Vec3::y);
        const bool fromBottom = lowest.y < 0.0F;
        const bool toTop = highest.y > reach_.max.y;
        if (!footprint_) {
            footprint_ = field();
            tops_ = field();
            undersides_ = field();
        } else {
            clearField(*footprint_);
            clearField(*tops_);
            clearField(*undersides_);
        }
        if (!footprint_ || !tops_ || !undersides_ || !raster(vertices, 0, *footprint_) ||
            !raster(vertices, 1, *tops_) || !raster(vertices, -1, *undersides_)) {
            return false;
        }
        const auto layers =
            static_cast<unsigned int>(std::max(reach_.max.y / voxels_.height, 1.0F));
        for (int i = 0; i < voxels_.side * voxels_.side; ++i) {
            if (columns(*footprint_)[static_cast<std::size_t>(i)] == nullptr) {
                continue;
            }
            const rcSpan* top = highestOf(*tops_, i);
            const rcSpan* underside = columns(*undersides_)[static_cast<std::size_t>(i)];
            if ((top == nullptr && !toTop) ||
                (top == nullptr && underside == nullptr && !(fromBottom && fills(vertices, i)))) {
                continue;
            }
            const unsigned int upper = top != nullptr ? top->smax : layers;
            unsigned int lower = 0;
            if (underside != nullptr) {
                lower = underside->smin;
            } else if (top != nullptr && !fromBottom) {
                lower = top->smin;
            }
            if (!rcAddSpan(context_, *solid_, i % voxels_.side, i / voxels_.side,
                           static_cast<unsigned short>(std::min(lower, upper - 1U)),
                           static_cast<unsigned short>(upper),
                           static_cast<unsigned char>(top != nullptr ? top->area : RC_NULL_AREA),
                           voxels_.agentClimb)) {
                return false;
            }
        }
        return true;
    }

    Context* context_;
    Voxels voxels_;
    Box reach_;
    float minUp_; ///< Of the normal of the steepest walkable triangle.
    Heightfield solid_;
    Heightfield footprint_;
    Heightfield tops_;
    Heightfield undersides_;
    std::vector<Vec3> chosen_; ///< Scratch.
    std::vector<unsigned char> areas_;
};

/// Marks what an agent would touch the blocker from.
void cut(Context& context, const Blocker& blocker, const Settings& settings, const Voxels& voxels,
         rcCompactHeightfield& field) {
    // Cells count by their centers: half a diagonal more, and none that it touches is left.
    const float margin = voxels.size * (std::numbers::sqrt2_v<float> * 0.5F);
    const float x = blocker.halfExtents.x + margin;
    const float z = blocker.halfExtents.z + margin;
    std::array<float, 12> corners{};
    constexpr std::array<Vec2, 4> kSigns{
        {{-1.0F, -1.0F}, {1.0F, -1.0F}, {1.0F, 1.0F}, {-1.0F, 1.0F}}};
    for (std::size_t i = 0; i < kSigns.size(); ++i) {
        const float along = kSigns[i].x * x;
        const float across = kSigns[i].y * z;
        corners[i * 3] = blocker.center.x + (blocker.axis.x * along) - (blocker.axis.y * across);
        corners[(i * 3) + 2] =
            blocker.center.z + (blocker.axis.y * along) + (blocker.axis.x * across);
    }
    // Who stands on top of it, or has it just above the head, is free.
    rcMarkConvexPolyArea(
        &context, corners.data(), 4,
        blocker.center.y - blocker.halfExtents.y - settings.agentHeight + voxels.height,
        blocker.center.y + blocker.halfExtents.y - voxels.height, RC_NULL_AREA, field);
}

[[nodiscard]] Result<std::vector<std::byte>> pack(const rcPolyMesh& mesh,
                                                  const rcPolyMeshDetail& detail,
                                                  const Settings& settings, const Voxels& voxels,
                                                  std::uint32_t x, std::uint32_t z) {
    const std::vector<unsigned short> flags(static_cast<std::size_t>(mesh.npolys), 1);
    const std::vector<unsigned char> areas(static_cast<std::size_t>(mesh.npolys), 0);
    dtNavMeshCreateParams params{};
    params.verts = mesh.verts;
    params.vertCount = mesh.nverts;
    params.polys = mesh.polys;
    params.polyFlags = flags.data();
    params.polyAreas = areas.data();
    params.polyCount = mesh.npolys;
    params.nvp = mesh.nvp;
    params.detailMeshes = detail.meshes;
    params.detailVerts = detail.verts;
    params.detailVertsCount = detail.nverts;
    params.detailTris = detail.tris;
    params.detailTriCount = detail.ntris;
    params.tileX = static_cast<int>(x);
    params.tileY = static_cast<int>(z);
    std::ranges::copy(mesh.bmin, std::begin(params.bmin));
    std::ranges::copy(mesh.bmax, std::begin(params.bmax));
    params.walkableHeight = settings.agentHeight;
    params.walkableRadius = settings.agentRadius;
    params.walkableClimb = settings.maxClimb;
    params.cs = voxels.size;
    params.ch = voxels.height;
    // The tree is sorted by qsort, whose order of equal elements differs between C libraries. The
    // few polygons of a tile are searched as fast one by one.
    params.buildBvTree = false;
    unsigned char* data = nullptr;
    int size = 0;
    if (!dtCreateNavMeshData(&params, &data, &size)) {
        return makeError(ErrorCode::InvalidArgument, "navigation tile: Detour rejects the mesh");
    }
    const std::unique_ptr<unsigned char, Deleter<dtFree>> owner(data);
    const auto bytes = std::as_bytes(std::span(data, static_cast<std::size_t>(size)));
    return std::vector<std::byte>(bytes.begin(), bytes.end());
}

} // namespace

Result<void> validate(const Settings& settings) {
    const Vec3& size = settings.size;
    const float tile = settings.cellSize * static_cast<float>(kTileCells);
    const float layer = settings.cellSize * 0.5F;
    // Written so that NaN fails.
    if (!(settings.cellSize >= 0.01F) || !(settings.cellSize <= 10.0F) || !(size.x > 0.0F) ||
        !(size.y > 0.0F) || !(size.z > 0.0F) ||
        !(size.x <= tile * static_cast<float>(kMaxTilesPerSide)) ||
        !(size.z <= tile * static_cast<float>(kMaxTilesPerSide)) ||
        !(size.y <= layer * kMaxLayers)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("navigation needs cellSize in [0.01, 10] m, bounds of at most "
                                     "{} x {} tiles of {} cells and {} half cells in height",
                                     kMaxTilesPerSide, kMaxTilesPerSide, kTileCells, kMaxLayers));
    }
    if (!(settings.agentRadius > 0.0F) ||
        !(settings.agentRadius <= settings.cellSize * kMaxRadiusCells) ||
        !(settings.agentHeight >= 2.0F * settings.cellSize) || !(settings.agentHeight <= size.y) ||
        !(settings.maxClimb >= 0.0F) || !(settings.maxClimb < settings.agentHeight) ||
        !(settings.maxSlope > 0.0F) || !(settings.maxSlope < std::numbers::pi_v<float> / 2.0F)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("navigation needs agentRadius in (0, {} cells], agentHeight "
                                     "from 2 cells to the height of the bounds, maxClimb below it "
                                     "and 0 < maxSlope < pi/2",
                                     kMaxRadiusCells));
    }
    const Voxels voxels = voxelsOf(settings);
    if (voxels.agentHeight + voxels.agentClimb > kMaxAgentLayers) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("navigation needs agentHeight and maxClimb of at most {} half "
                                     "cells together: make cellSize larger",
                                     kMaxAgentLayers));
    }
    return {};
}

TileCounts tileCounts(const Settings& settings) noexcept {
    const float tile = settings.cellSize * static_cast<float>(kTileCells);
    const auto count = [tile](float size) {
        return static_cast<std::uint32_t>(std::max(cellsUp(size, tile), 1));
    };
    return {.x = count(settings.size.x), .z = count(settings.size.z)};
}

Box tileReach(const Settings& settings, std::uint32_t x, std::uint32_t z) noexcept {
    const Voxels voxels = voxelsOf(settings);
    const float side = static_cast<float>(voxels.side) * voxels.size;
    const auto start = [&voxels](std::uint32_t tile) {
        return static_cast<float>(static_cast<int>(tile * kTileCells) - voxels.border) *
               voxels.size;
    };
    const Vec3 min{start(x), 0.0F, start(z)};
    return {.min = min, .max = {min.x + side, settings.size.y, min.z + side}};
}

Result<std::vector<std::byte>> buildTile(const Settings& settings, std::uint32_t x, std::uint32_t z,
                                         const Geometry& geometry) {
    const Voxels voxels = voxelsOf(settings);
    const Box reach = tileReach(settings, x, z);
    Context context;
    Rasterizer rasterizer(context, settings, voxels, reach);
    for (const Part& part : geometry.parts) {
        if (part.vertexCount != 0 &&
            !rasterizer.add(geometry.vertices.subspan(part.firstVertex, part.vertexCount),
                            part.solid)) {
            return context.error("rasterization");
        }
    }
    rcHeightfield* solid = rasterizer.result();
    if (solid == nullptr) {
        return context.error("allocation");
    }
    rcFilterLowHangingWalkableObstacles(&context, voxels.agentClimb, *solid);
    rcFilterLedgeSpans(&context, voxels.agentHeight, voxels.agentClimb, *solid);
    rcFilterWalkableLowHeightSpans(&context, voxels.agentHeight, *solid);

    const CompactHeightfield open(rcAllocCompactHeightfield());
    if (open == nullptr || !rcBuildCompactHeightfield(&context, voxels.agentHeight,
                                                      voxels.agentClimb, *solid, *open)) {
        return context.error("the compact heightfield");
    }
    if (open->spanCount == 0) {
        return {};
    }
    for (const Blocker& blocker : geometry.blockers) {
        cut(context, blocker, settings, voxels, *open);
    }
    if (!rcErodeWalkableArea(&context, voxels.agentRadius, *open) ||
        !rcBuildLayerRegions(&context, *open, voxels.border, kMinRegionCells)) {
        return context.error("the regions");
    }
    const ContourSet contours(rcAllocContourSet());
    if (contours == nullptr || !rcBuildContours(&context, *open, kMaxOutlineError, 0, *contours)) {
        return context.error("the outlines");
    }
    if (contours->nconts == 0) {
        return {};
    }
    const PolyMesh mesh(rcAllocPolyMesh());
    if (mesh == nullptr || !rcBuildPolyMesh(&context, *contours, DT_VERTS_PER_POLYGON, *mesh)) {
        return context.error("the polygons");
    }
    if (mesh->npolys == 0) {
        return {};
    }
    const PolyMeshDetail detail(rcAllocPolyMeshDetail());
    if (detail == nullptr ||
        !rcBuildPolyMeshDetail(&context, *mesh, *open, kDetailDistance * voxels.size,
                               kDetailError * voxels.height, *detail)) {
        return context.error("the heights");
    }
    return pack(*mesh, *detail, settings, voxels, x, z);
}

} // namespace kagami::navigation

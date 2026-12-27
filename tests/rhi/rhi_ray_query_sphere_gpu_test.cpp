// SPDX-License-Identifier: Apache-2.0
// Ray-only diagnostic test for issue #65: traces deterministic rays from outside and inside the
// GlassView smooth sphere (makeSphere(48, 96), radius 0.5 m, center (-1.2, 0, -3)) and compares
// GPU RayQuery hit attributes against a double-precision CPU closest-hit reference.

#include "gpu_test_support.hpp"

#include <kagami/core/math.hpp>
#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace rhi = kagami::rhi;
namespace rg = kagami::rg;
namespace test = kagami::test;
using kagami::Vec3;
using kagami::Vec3d;
using rhi::QueueType;

namespace {

constexpr std::uint32_t kSphereRings = 48;
constexpr std::uint32_t kSphereSegments = 96;
constexpr std::uint32_t kExpectedInstanceId = 1;
constexpr float kSphereRadius = 0.5F;
constexpr Vec3 kSphereCenter{-1.2F, 0.0F, -3.0F};
constexpr float kRayTMax = 20.0F;

// Ambiguity thresholds for the CPU reference filter.
constexpr double kEdgeMargin = 1e-3;
constexpr double kTieDistance = 1e-4;
constexpr double kGrazingCos = 1e-3;

// Tolerances between GPU float32 RayQuery results and CPU double-precision reference.
constexpr double kMaxDistanceError = 1e-4;
constexpr double kMaxPositionError = 1e-4;
constexpr double kMaxBarycentricError = 1e-3;

// Mirrors of tests/rhi/shaders/ray_query_sphere.slang (scalar layout).
struct RayInput {
    std::array<float, 3> origin;
    float tMin;
    std::array<float, 3> direction;
    float tMax;
};
static_assert(sizeof(RayInput) == 32);

struct RayHitOutput {
    std::uint32_t hit;
    std::uint32_t instance;
    std::uint32_t primitive;
    std::uint32_t frontFace;
    std::array<float, 2> barycentrics;
    float t;
    std::uint32_t padding;
};
static_assert(sizeof(RayHitOutput) == 32);

struct RayQuerySphereParams {
    std::uint64_t rays = 0;
    std::uint64_t hits = 0;
    std::uint64_t accelerationStructure = 0;
    std::uint32_t rayCount = 0;
    std::uint32_t padding = 0;
};
static_assert(sizeof(RayQuerySphereParams) == 32);

enum class RayGroup : std::uint8_t {
    OutsideStatic,
    OutsidePan,
    OutsideFaces,
    InsideCenter,
    InsideEntry,
};

[[nodiscard]] std::string_view groupName(RayGroup group) {
    switch (group) {
    case RayGroup::OutsideStatic:
        return "outside-static";
    case RayGroup::OutsidePan:
        return "outside-pan";
    case RayGroup::OutsideFaces:
        return "outside-faces";
    case RayGroup::InsideCenter:
        return "inside-center";
    case RayGroup::InsideEntry:
        return "inside-entry";
    }
    return "unknown";
}

struct TriMeta {
    std::uint32_t ring = 0;
    std::uint32_t segment = 0;
    std::uint8_t triInCell = 0; // 0 = first triangle {a, b, a+1}, 1 = second {a+1, b, b+1}.
};

struct RingBounds {
    std::uint32_t firstTri = 0;
    std::uint32_t triCount = 0;
    Vec3d minPos{};
    Vec3d maxPos{};
};

struct SphereMesh {
    std::vector<kagami::gpu::MeshVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<Vec3d> worldPositions;
    std::vector<TriMeta> triMeta;
    std::vector<RingBounds> ringBounds;
};

[[nodiscard]] Vec3d scale(Vec3d v, double s) {
    return {v.x * s, v.y * s, v.z * s};
}
[[nodiscard]] double dot(Vec3d a, Vec3d b) {
    return (a.x * b.x) + (a.y * b.y) + (a.z * b.z);
}
[[nodiscard]] double length(Vec3d v) {
    return std::sqrt(dot(v, v));
}
[[nodiscard]] Vec3d cross(Vec3d a, Vec3d b) {
    return {(a.y * b.z) - (a.z * b.y), (a.z * b.x) - (a.x * b.z), (a.x * b.y) - (a.y * b.x)};
}

/// Builds the exact UV sphere from tests/renderer/renderer_fixtures.hpp::makeSphere(48, 96),
/// plus world-space double positions and per-ring AABBs for fast exact CPU closest-hit queries.
[[nodiscard]] SphereMesh makeGlassViewSphere() {
    SphereMesh mesh;
    for (std::uint32_t r = 0; r <= kSphereRings; ++r) {
        const float theta = kagami::kPi * static_cast<float>(r) / static_cast<float>(kSphereRings);
        for (std::uint32_t s = 0; s <= kSphereSegments; ++s) {
            const float phi =
                2.0F * kagami::kPi * static_cast<float>(s) / static_cast<float>(kSphereSegments);
            const Vec3 n{std::sin(theta) * std::cos(phi), std::cos(theta),
                         -std::sin(theta) * std::sin(phi)};
            mesh.vertices.push_back(kagami::gpu::MeshVertex{
                .position = {n.x, n.y, n.z},
                .normal = {n.x, n.y, n.z},
                .tangent = {-std::sin(phi), 0.0F, -std::cos(phi), 1.0F},
                .uv = {static_cast<float>(s) / static_cast<float>(kSphereSegments),
                       static_cast<float>(r) / static_cast<float>(kSphereRings)}});
            mesh.worldPositions.push_back(
                {(static_cast<double>(kSphereRadius) * static_cast<double>(n.x)) +
                     static_cast<double>(kSphereCenter.x),
                 (static_cast<double>(kSphereRadius) * static_cast<double>(n.y)) +
                     static_cast<double>(kSphereCenter.y),
                 (static_cast<double>(kSphereRadius) * static_cast<double>(n.z)) +
                     static_cast<double>(kSphereCenter.z)});
        }
    }

    const std::uint32_t stride = kSphereSegments + 1;
    mesh.ringBounds.resize(kSphereRings);
    for (std::uint32_t r = 0; r < kSphereRings; ++r) {
        RingBounds& bounds = mesh.ringBounds[r];
        bounds.firstTri = static_cast<std::uint32_t>(mesh.triMeta.size());
        constexpr double kInf = std::numeric_limits<double>::infinity();
        bounds.minPos = {kInf, kInf, kInf};
        bounds.maxPos = {-kInf, -kInf, -kInf};
        const auto includeVertex = [&](std::uint32_t idx) {
            const Vec3d p = mesh.worldPositions[idx];
            bounds.minPos = {std::min(bounds.minPos.x, p.x), std::min(bounds.minPos.y, p.y),
                             std::min(bounds.minPos.z, p.z)};
            bounds.maxPos = {std::max(bounds.maxPos.x, p.x), std::max(bounds.maxPos.y, p.y),
                             std::max(bounds.maxPos.z, p.z)};
        };
        for (std::uint32_t s = 0; s < kSphereSegments; ++s) {
            const std::uint32_t a = (r * stride) + s;
            const std::uint32_t b = a + stride;
            if (r != 0) {
                mesh.indices.insert(mesh.indices.end(), {a, b, a + 1});
                mesh.triMeta.push_back({.ring = r, .segment = s, .triInCell = 0});
                includeVertex(a);
                includeVertex(b);
                includeVertex(a + 1);
            }
            if (r + 1 != kSphereRings) {
                mesh.indices.insert(mesh.indices.end(), {a + 1, b, b + 1});
                mesh.triMeta.push_back({.ring = r, .segment = s, .triInCell = 1});
                includeVertex(a + 1);
                includeVertex(b);
                includeVertex(b + 1);
            }
        }
        bounds.triCount = static_cast<std::uint32_t>(mesh.triMeta.size()) - bounds.firstTri;
        constexpr double kPad = 1e-3;
        bounds.minPos = {bounds.minPos.x - kPad, bounds.minPos.y - kPad, bounds.minPos.z - kPad};
        bounds.maxPos = {bounds.maxPos.x + kPad, bounds.maxPos.y + kPad, bounds.maxPos.z + kPad};
    }
    return mesh;
}

[[nodiscard]] bool intersectsAabb(Vec3d orig, Vec3d dir, double tMin, double tMax, Vec3d lo,
                                  Vec3d hi) {
    const std::array<double, 3> o{orig.x, orig.y, orig.z};
    const std::array<double, 3> d{dir.x, dir.y, dir.z};
    const std::array<double, 3> bmin{lo.x, lo.y, lo.z};
    const std::array<double, 3> bmax{hi.x, hi.y, hi.z};
    double enter = tMin;
    double exit = tMax;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        if (std::abs(d.at(axis)) <= 1e-15) {
            if (o.at(axis) < bmin.at(axis) || o.at(axis) > bmax.at(axis)) {
                return false;
            }
            continue;
        }
        const double inv = 1.0 / d.at(axis);
        double t0 = (bmin.at(axis) - o.at(axis)) * inv;
        double t1 = (bmax.at(axis) - o.at(axis)) * inv;
        if (t0 > t1) {
            std::swap(t0, t1);
        }
        enter = std::max(enter, t0);
        exit = std::min(exit, t1);
        if (enter > exit) {
            return false;
        }
    }
    return true;
}

struct TriangleTest {
    bool inBand = false;
    bool strictHit = false;
    bool frontFace = false;
    bool grazing = false;
    double minW = 0.0;
    double w1 = 0.0;
    double w2 = 0.0;
    double t = 0.0;
    Vec3d position{};
};

[[nodiscard]] TriangleTest intersectTriangle(Vec3d orig, Vec3d dir, double tMin, double tMax,
                                             Vec3d p0, Vec3d p1, Vec3d p2) {
    const Vec3d e1 = p1 - p0;
    const Vec3d e2 = p2 - p0;
    const Vec3d pvec = cross(dir, e2);
    const double det = dot(e1, pvec);
    if (std::abs(det) <= 1e-12) {
        return {};
    }
    const double invDet = 1.0 / det;
    const Vec3d tvec = orig - p0;
    const double w1 = dot(tvec, pvec) * invDet;
    const Vec3d qvec = cross(tvec, e1);
    const double w2 = dot(dir, qvec) * invDet;
    const double w0 = 1.0 - w1 - w2;
    const double t = dot(e2, qvec) * invDet;
    if (t <= tMin || t >= tMax) {
        return {};
    }
    const double minW = std::min({w0, w1, w2});
    if (minW < -kEdgeMargin) {
        return {};
    }
    TriangleTest out{.inBand = true, .minW = minW, .w1 = w1, .w2 = w2, .t = t};
    if (minW < 0.0) {
        return out;
    }
    const Vec3d geom = cross(e1, e2);
    const double geomLen = length(geom);
    const double dirLen = length(dir);
    const double cosAngle =
        geomLen > 0.0 && dirLen > 0.0 ? dot(geom, dir) / (geomLen * dirLen) : 0.0;
    out.strictHit = true;
    // On our outward CCW sphere (without VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR),
    // outside-in hits have dot(cross(e1, e2), dir) < 0 and report frontFace=true.
    out.frontFace = dot(geom, dir) < 0.0;
    out.grazing = std::abs(cosAngle) < kGrazingCos;
    out.position = scale(p0, w0) + scale(p1, w1) + scale(p2, w2);
    return out;
}

struct CpuHit {
    bool ambiguous = false;
    bool hit = false;
    std::uint32_t primitive = 0;
    bool frontFace = false;
    double w1 = 0.0;
    double w2 = 0.0;
    double t = 0.0;
    Vec3d position{};
};

[[nodiscard]] CpuHit traceCpuClosest(const SphereMesh& mesh, const RayInput& ray) {
    const Vec3d orig{ray.origin[0], ray.origin[1], ray.origin[2]};
    const Vec3d dir{ray.direction[0], ray.direction[1], ray.direction[2]};
    CpuHit best;
    best.t = std::numeric_limits<double>::infinity();
    double bestMinW = 0.0;
    bool bestGrazing = false;
    double secondBestT = std::numeric_limits<double>::infinity();
    double nearestNearEdgeT = std::numeric_limits<double>::infinity();

    for (const RingBounds& ring : mesh.ringBounds) {
        if (!intersectsAabb(orig, dir, ray.tMin, ray.tMax, ring.minPos, ring.maxPos)) {
            continue;
        }
        for (std::uint32_t i = 0; i < ring.triCount; ++i) {
            const std::uint32_t prim = ring.firstTri + i;
            const std::size_t base = std::size_t{prim} * 3;
            const TriangleTest tri = intersectTriangle(orig, dir, ray.tMin, ray.tMax,
                                                       mesh.worldPositions[mesh.indices[base]],
                                                       mesh.worldPositions[mesh.indices[base + 1]],
                                                       mesh.worldPositions[mesh.indices[base + 2]]);
            if (!tri.inBand) {
                continue;
            }
            if (tri.minW < kEdgeMargin) {
                nearestNearEdgeT = std::min(nearestNearEdgeT, tri.t);
            }
            if (!tri.strictHit) {
                continue;
            }
            if (tri.t < best.t) {
                secondBestT = best.t;
                best = {.ambiguous = false,
                        .hit = true,
                        .primitive = prim,
                        .frontFace = tri.frontFace,
                        .w1 = tri.w1,
                        .w2 = tri.w2,
                        .t = tri.t,
                        .position = tri.position};
                bestMinW = tri.minW;
                bestGrazing = tri.grazing;
            } else if (tri.t < secondBestT) {
                secondBestT = tri.t;
            }
        }
    }

    if (best.hit) {
        best.ambiguous = bestMinW < kEdgeMargin || bestGrazing ||
                         (secondBestT - best.t) < kTieDistance ||
                         nearestNearEdgeT < best.t + kTieDistance;
    } else {
        best.ambiguous = nearestNearEdgeT < ray.tMax;
    }
    return best;
}

struct DiagnosticRay {
    RayInput input{};
    RayGroup group = RayGroup::OutsideStatic;
};

void appendCameraGrid(std::vector<DiagnosticRay>& rays, Vec3 origin, std::uint32_t gridSize,
                      RayGroup group) {
    const Vec3 forward = kagami::normalize(kSphereCenter - origin);
    const Vec3 right = kagami::normalize(kagami::cross(forward, Vec3{0.0F, 1.0F, 0.0F}));
    const Vec3 up = kagami::cross(right, forward);
    constexpr float kHalfSpan = 0.55F;
    for (std::uint32_t y = 0; y < gridSize; ++y) {
        const float v =
            ((2.0F * (static_cast<float>(y) + 0.5F) / static_cast<float>(gridSize)) - 1.0F) *
            kHalfSpan;
        for (std::uint32_t x = 0; x < gridSize; ++x) {
            const float u =
                ((2.0F * (static_cast<float>(x) + 0.5F) / static_cast<float>(gridSize)) - 1.0F) *
                kHalfSpan;
            const Vec3 target = kSphereCenter + (u * right) + (v * up);
            const Vec3 dir = kagami::normalize(target - origin);
            rays.push_back({.input = {.origin = {origin.x, origin.y, origin.z},
                                      .tMin = 0.0F,
                                      .direction = {dir.x, dir.y, dir.z},
                                      .tMax = kRayTMax},
                            .group = group});
        }
    }
}

void appendFibonacciSphere(std::vector<DiagnosticRay>& rays, Vec3 origin, std::uint32_t count,
                           RayGroup group) {
    constexpr double kGoldenAngle = 2.39996322972865332;
    for (std::uint32_t i = 0; i < count; ++i) {
        const double z =
            1.0 - ((2.0 * (static_cast<double>(i) + 0.5)) / static_cast<double>(count));
        const double radius = std::sqrt(std::max(0.0, 1.0 - (z * z)));
        const double theta = kGoldenAngle * static_cast<double>(i);
        const Vec3 dir = kagami::normalize(Vec3{static_cast<float>(radius * std::cos(theta)),
                                                static_cast<float>(z),
                                                static_cast<float>(radius * std::sin(theta))});
        rays.push_back({.input = {.origin = {origin.x, origin.y, origin.z},
                                  .tMin = 0.0F,
                                  .direction = {dir.x, dir.y, dir.z},
                                  .tMax = kRayTMax},
                        .group = group});
    }
}

[[nodiscard]] std::vector<DiagnosticRay> buildDiagnosticRays(const SphereMesh& mesh) {
    std::vector<DiagnosticRay> rays;
    rays.reserve(7400);
    appendCameraGrid(rays, {0.0F, 0.3F, 0.0F}, 48, RayGroup::OutsideStatic);
    appendCameraGrid(rays, {0.4F, 0.3F, 0.0F}, 32, RayGroup::OutsidePan);

    const auto triCount = static_cast<std::uint32_t>(mesh.triMeta.size());
    for (std::uint32_t prim = 0; prim < triCount; prim += 6) {
        const std::size_t base = std::size_t{prim} * 3;
        const Vec3d p0 = mesh.worldPositions[mesh.indices[base]];
        const Vec3d p1 = mesh.worldPositions[mesh.indices[base + 1]];
        const Vec3d p2 = mesh.worldPositions[mesh.indices[base + 2]];
        const Vec3d target = scale(p0, 0.37) + scale(p1, 0.29) + scale(p2, 0.34);
        const Vec3 targetF{static_cast<float>(target.x), static_cast<float>(target.y),
                           static_cast<float>(target.z)};
        const Vec3 radial = kagami::normalize(targetF - kSphereCenter);
        const Vec3 origin = targetF + (1.5F * radial);
        const Vec3 dir = kagami::normalize(targetF - origin);
        rays.push_back({.input = {.origin = {origin.x, origin.y, origin.z},
                                  .tMin = 0.0F,
                                  .direction = {dir.x, dir.y, dir.z},
                                  .tMax = kRayTMax},
                        .group = RayGroup::OutsideFaces});
    }

    appendFibonacciSphere(rays, kSphereCenter, 1536, RayGroup::InsideCenter);
    const Vec3 insideEntry{kSphereCenter.x + 0.15F, kSphereCenter.y + 0.05F,
                           kSphereCenter.z + 0.35F};
    appendFibonacciSphere(rays, insideEntry, 1024, RayGroup::InsideEntry);
    return rays;
}

[[nodiscard]] Vec3d reconstructPoint(const SphereMesh& mesh, std::uint32_t primitive, float w1,
                                     float w2) {
    const std::size_t base = std::size_t{primitive} * 3;
    const Vec3d p0 = mesh.worldPositions[mesh.indices[base]];
    const Vec3d p1 = mesh.worldPositions[mesh.indices[base + 1]];
    const Vec3d p2 = mesh.worldPositions[mesh.indices[base + 2]];
    const double dw1 = w1;
    const double dw2 = w2;
    return scale(p0, 1.0 - dw1 - dw2) + scale(p1, dw1) + scale(p2, dw2);
}

struct ComparisonResult {
    std::vector<CpuHit> cpuHits;
    std::vector<bool> failed;
    std::vector<std::size_t> failingIndices;
    std::uint32_t unambiguousCount = 0;
    std::uint32_t outsideHitCount = 0;
    std::uint32_t insideHitCount = 0;
    std::uint32_t hitStatusMismatches = 0;
    std::uint32_t instanceMismatches = 0;
    std::uint32_t primitiveMismatches = 0;
    std::uint32_t frontFaceMismatches = 0;
    std::uint32_t distanceMismatches = 0;
    std::uint32_t positionMismatches = 0;
    std::uint32_t barycentricMismatches = 0;
    std::array<std::uint32_t, 2> failingByTriInCell{0, 0};
};

[[nodiscard]] bool checkHitMismatch(const SphereMesh& sphere, const RayInput& in,
                                    const RayHitOutput& gpu, const CpuHit& cpu,
                                    ComparisonResult& out) {
    if ((gpu.hit == 1U) != cpu.hit) {
        ++out.hitStatusMismatches;
        return true;
    }
    if (!cpu.hit) {
        return false;
    }
    bool rayFailed = false;
    if (gpu.instance != kExpectedInstanceId) {
        ++out.instanceMismatches;
        rayFailed = true;
    }
    if (gpu.primitive != cpu.primitive) {
        ++out.primitiveMismatches;
        rayFailed = true;
    }
    if ((gpu.frontFace == 1U) != cpu.frontFace) {
        ++out.frontFaceMismatches;
        rayFailed = true;
    }
    if (std::abs(static_cast<double>(gpu.t) - cpu.t) > kMaxDistanceError) {
        ++out.distanceMismatches;
        rayFailed = true;
    }
    if (gpu.primitive < sphere.triMeta.size()) {
        const Vec3d pBary =
            reconstructPoint(sphere, gpu.primitive, gpu.barycentrics[0], gpu.barycentrics[1]);
        const Vec3d pRay{
            static_cast<double>(in.origin[0]) + (static_cast<double>(gpu.t) * in.direction[0]),
            static_cast<double>(in.origin[1]) + (static_cast<double>(gpu.t) * in.direction[1]),
            static_cast<double>(in.origin[2]) + (static_cast<double>(gpu.t) * in.direction[2])};
        if (length(pBary - pRay) > kMaxPositionError) {
            ++out.positionMismatches;
            rayFailed = true;
        }
    } else {
        ++out.positionMismatches;
        rayFailed = true;
    }
    if (std::abs(static_cast<double>(gpu.barycentrics[0]) - cpu.w1) > kMaxBarycentricError ||
        std::abs(static_cast<double>(gpu.barycentrics[1]) - cpu.w2) > kMaxBarycentricError) {
        ++out.barycentricMismatches;
        rayFailed = true;
    }
    return rayFailed;
}

[[nodiscard]] ComparisonResult compareHits(const SphereMesh& sphere,
                                           std::span<const DiagnosticRay> rays,
                                           std::span<const RayHitOutput> gpuHits) {
    ComparisonResult out;
    out.cpuHits.resize(rays.size());
    out.failed.assign(rays.size(), false);
    for (std::size_t i = 0; i < rays.size(); ++i) {
        const CpuHit cpu = traceCpuClosest(sphere, rays[i].input);
        out.cpuHits[i] = cpu;
        if (cpu.ambiguous) {
            continue;
        }
        ++out.unambiguousCount;
        const bool isInside =
            rays[i].group == RayGroup::InsideCenter || rays[i].group == RayGroup::InsideEntry;
        if (cpu.hit) {
            ++(isInside ? out.insideHitCount : out.outsideHitCount);
        }
        if (checkHitMismatch(sphere, rays[i].input, gpuHits[i], cpu, out)) {
            out.failed[i] = true;
            out.failingIndices.push_back(i);
            if (cpu.hit && cpu.primitive < sphere.triMeta.size()) {
                ++out.failingByTriInCell.at(sphere.triMeta[cpu.primitive].triInCell);
            }
        }
    }
    return out;
}

void printRayRecord(std::ostream& os, std::size_t index, const DiagnosticRay& ray,
                    const RayHitOutput& gpu, const CpuHit& cpu, const SphereMesh& mesh,
                    std::string_view tag) {
    os << std::fixed << std::setprecision(6) << "  [" << tag << "] ray=" << index
       << " group=" << groupName(ray.group) << " orig=(" << ray.input.origin[0] << ","
       << ray.input.origin[1] << "," << ray.input.origin[2] << ") dir=(" << ray.input.direction[0]
       << "," << ray.input.direction[1] << "," << ray.input.direction[2] << ")\n"
       << "    GPU: hit=" << gpu.hit << " inst=" << gpu.instance << " prim=" << gpu.primitive;
    if (gpu.hit == 1 && gpu.primitive < mesh.triMeta.size()) {
        const TriMeta m = mesh.triMeta[gpu.primitive];
        const Vec3d pBary =
            reconstructPoint(mesh, gpu.primitive, gpu.barycentrics[0], gpu.barycentrics[1]);
        const Vec3d pRay{static_cast<double>(ray.input.origin[0]) +
                             (static_cast<double>(gpu.t) * ray.input.direction[0]),
                         static_cast<double>(ray.input.origin[1]) +
                             (static_cast<double>(gpu.t) * ray.input.direction[1]),
                         static_cast<double>(ray.input.origin[2]) +
                             (static_cast<double>(gpu.t) * ray.input.direction[2])};
        os << " cell(r=" << m.ring << ",s=" << m.segment << ",tri=" << static_cast<int>(m.triInCell)
           << ") front=" << gpu.frontFace << " bary=(" << gpu.barycentrics[0] << ","
           << gpu.barycentrics[1] << ") t=" << gpu.t << " |pBary-pRay|=" << length(pBary - pRay);
    }
    os << "\n    CPU: hit=" << (cpu.hit ? 1 : 0) << " prim=" << cpu.primitive;
    if (cpu.hit && cpu.primitive < mesh.triMeta.size()) {
        const TriMeta m = mesh.triMeta[cpu.primitive];
        os << " cell(r=" << m.ring << ",s=" << m.segment << ",tri=" << static_cast<int>(m.triInCell)
           << ") front=" << (cpu.frontFace ? 1 : 0) << " bary=(" << cpu.w1 << "," << cpu.w2
           << ") t=" << cpu.t;
    }
    os << '\n';
}

void dumpMismatchReport(const rhi::AdapterInfo& adapter, const SphereMesh& sphere,
                        std::span<const DiagnosticRay> rays, std::span<const RayHitOutput> gpuHits,
                        const ComparisonResult& result) {
    std::cerr << "\n[ray_query_sphere] MISMATCH SUMMARY\n"
              << "  adapter: " << adapter.name << " (" << adapter.driverInfo << ")"
              << " vendor=0x" << std::hex << adapter.vendorId << " device=0x" << adapter.deviceId
              << std::dec << '\n'
              << "  rays: total=" << rays.size() << " unambiguous=" << result.unambiguousCount
              << " outsideHits=" << result.outsideHitCount
              << " insideHits=" << result.insideHitCount
              << " failing=" << result.failingIndices.size() << '\n'
              << "  breakdown: hitStatus=" << result.hitStatusMismatches
              << " instance=" << result.instanceMismatches
              << " primitive=" << result.primitiveMismatches
              << " frontFace=" << result.frontFaceMismatches << " t=" << result.distanceMismatches
              << " pos(|pBary-pRay|)=" << result.positionMismatches
              << " bary=" << result.barycentricMismatches << '\n'
              << "  cpu-hit failing by grid-cell triangle: tri0=" << result.failingByTriInCell[0]
              << " tri1=" << result.failingByTriInCell[1] << '\n';
    constexpr std::size_t kMaxDump = 16;
    const std::size_t dumpCount = std::min(result.failingIndices.size(), kMaxDump);
    for (std::size_t k = 0; k < dumpCount; ++k) {
        const std::size_t idx = result.failingIndices[k];
        printRayRecord(std::cerr, idx, rays[idx], gpuHits[idx], result.cpuHits[idx], sphere,
                       "FAIL");
        const auto isPassingNeighbor = [&](std::size_t n) {
            return !result.failed[n] && !result.cpuHits[n].ambiguous &&
                   rays[n].group == rays[idx].group;
        };
        if (idx > 0 && isPassingNeighbor(idx - 1)) {
            printRayRecord(std::cerr, idx - 1, rays[idx - 1], gpuHits[idx - 1],
                           result.cpuHits[idx - 1], sphere, "NEIGHBOR_PASS");
        } else if (idx + 1 < rays.size() && isPassingNeighbor(idx + 1)) {
            printRayRecord(std::cerr, idx + 1, rays[idx + 1], gpuHits[idx + 1],
                           result.cpuHits[idx + 1], sphere, "NEIGHBOR_PASS");
        }
    }
}

} // namespace

TEST_CASE("compute RayQuery on GlassView sphere matches CPU double-precision hits") {
    auto device = test::createDevice();
    const auto spirv = test::loadSpirv("rhi/shaders/ray_query_sphere");
    const auto pipeline =
        test::value(device->createComputePipeline(rhi::ComputePipelineDesc{
                        .compute = {spirv, "computeMain"}, .debugName = "ray_query_sphere"}),
                    "createComputePipeline");

    const SphereMesh sphere = makeGlassViewSphere();
    REQUIRE(sphere.triMeta.size() == 9024);

    const auto vertexBuffer =
        test::hostBuffer(*device, sphere.vertices.size() * sizeof(kagami::gpu::MeshVertex),
                         rhi::MemoryLocation::Upload, rhi::BufferUsage::AccelerationStructureInput,
                         "sphere_vertices");
    const auto indexBuffer = test::hostBuffer(
        *device, sphere.indices.size() * sizeof(std::uint32_t), rhi::MemoryLocation::Upload,
        rhi::BufferUsage::AccelerationStructureInput, "sphere_indices");
    test::upload(*device, vertexBuffer, std::span<const kagami::gpu::MeshVertex>(sphere.vertices));
    test::upload(*device, indexBuffer, std::span<const std::uint32_t>(sphere.indices));

    const std::array triangles{
        rhi::BlasTriangles{.vertexBuffer = vertexBuffer,
                           .vertexCount = static_cast<std::uint32_t>(sphere.vertices.size()),
                           .vertexStride = sizeof(kagami::gpu::MeshVertex),
                           .indexBuffer = indexBuffer,
                           .triangleCount = static_cast<std::uint32_t>(sphere.triMeta.size())}};
    const auto blas = test::value(
        device->createBlas(rhi::BlasDesc{.geometries = triangles, .debugName = "sphere_blas"}),
        "createBlas");
    const auto tlas = test::value(
        device->createTlas(rhi::TlasDesc{.maxInstances = 1, .debugName = "sphere_tlas"}),
        "createTlas");

    kagami::gpu::Float3x4 transform{};
    transform.rows[0] = {.x = kSphereRadius, .y = 0.0F, .z = 0.0F, .w = kSphereCenter.x};
    transform.rows[1] = {.x = 0.0F, .y = kSphereRadius, .z = 0.0F, .w = kSphereCenter.y};
    transform.rows[2] = {.x = 0.0F, .y = 0.0F, .z = kSphereRadius, .w = kSphereCenter.z};
    const std::array instance{
        rhi::makeInstance(transform, device->accelerationStructureAddress(blas),
                          kExpectedInstanceId, 0xFFU, rhi::kInstanceForceOpaque)};
    const auto instanceBuffer =
        test::hostBuffer(*device, sizeof(instance), rhi::MemoryLocation::Upload,
                         rhi::BufferUsage::AccelerationStructureInput, "sphere_instances");
    test::upload(*device, instanceBuffer,
                 std::span<const rhi::AccelerationStructureInstance>(instance));

    const auto makeScratch = [&](rhi::AccelerationStructureHandle structure, const char* name) {
        const rhi::AccelerationStructureSizes sizes = device->accelerationStructureSizes(structure);
        return test::value(device->createBuffer(rhi::BufferDesc{
                               .size = sizes.buildScratch,
                               .usage = rhi::BufferUsage::AccelerationStructureScratch,
                               .category = rhi::MemoryCategory::AccelerationStructures,
                               .debugName = name}),
                           "scratch");
    };
    const auto blasScratch = makeScratch(blas, "sphere_blas_scratch");
    const auto tlasScratch = makeScratch(tlas, "sphere_tlas_scratch");

    const std::vector<DiagnosticRay> diagnosticRays = buildDiagnosticRays(sphere);
    std::vector<RayInput> rayInputs;
    rayInputs.reserve(diagnosticRays.size());
    for (const DiagnosticRay& r : diagnosticRays) {
        rayInputs.push_back(r.input);
    }

    const auto rayBuffer =
        test::hostBuffer(*device, rayInputs.size() * sizeof(RayInput), rhi::MemoryLocation::Upload,
                         rhi::BufferUsage::Storage, "sphere_rays");
    const auto hitBuffer =
        test::hostBuffer(*device, rayInputs.size() * sizeof(RayHitOutput),
                         rhi::MemoryLocation::Readback, rhi::BufferUsage::Storage, "sphere_hits");
    test::upload(*device, rayBuffer, std::span<const RayInput>(rayInputs));

    // Trace by device address: Intel Windows driver 32.0.101.9261 misses non-zero AS descriptor
    // slots (#231).
    const RayQuerySphereParams params{.rays = device->bufferAddress(rayBuffer),
                                      .hits = device->bufferAddress(hitBuffer),
                                      .accelerationStructure =
                                          device->accelerationStructureAddress(tlas),
                                      .rayCount = static_cast<std::uint32_t>(rayInputs.size())};

    rg::RenderGraph graph(device.get());
    test::runFrame(*device, graph, [&](rg::RenderGraph& g) {
        const auto vertsId = test::importBuffer(g, vertexBuffer, "sphere_vertices");
        const auto idxsId = test::importBuffer(g, indexBuffer, "sphere_indices");
        const auto instsId = test::importBuffer(g, instanceBuffer, "sphere_instances");
        const auto raysId = test::importBuffer(g, rayBuffer, "sphere_rays");
        auto blasId = g.importAccelerationStructure(blas, rg::ImportDesc{.name = "sphere_blas"});
        auto tlasId = g.importAccelerationStructure(tlas, rg::ImportDesc{.name = "sphere_tlas"});
        auto blasScratchId = test::importBuffer(g, blasScratch, "sphere_blas_scratch");
        auto tlasScratchId = test::importBuffer(g, tlasScratch, "sphere_tlas_scratch");
        auto outId = test::importBuffer(g, hitBuffer, "sphere_hits");
        const rhi::BlasTriangles* geom = triangles.data();

        {
            auto pass = g.addPass("build_blas", QueueType::Graphics,
                                  [blasId, blasScratchId, geom](rg::PassContext& context) {
                                      context.commands().buildBlas(
                                          context.accelerationStructure(blasId), std::span(geom, 1),
                                          rhi::BuildMode::Build, context.buffer(blasScratchId), 0);
                                  });
            pass.read(vertsId, rg::Access::AccelerationStructureBuildInput);
            pass.read(idxsId, rg::Access::AccelerationStructureBuildInput);
            blasScratchId = pass.write(blasScratchId, rg::Access::AccelerationStructureScratch);
            blasId = pass.write(blasId, rg::Access::AccelerationStructureWrite);
        }
        {
            auto pass =
                g.addPass("build_tlas", QueueType::Graphics,
                          [tlasId, instsId, tlasScratchId](rg::PassContext& context) {
                              context.commands().buildTlas(
                                  context.accelerationStructure(tlasId), context.buffer(instsId), 0,
                                  1, rhi::BuildMode::Build, context.buffer(tlasScratchId), 0);
                          });
            pass.read(blasId, rg::Access::AccelerationStructureBuildRead);
            pass.read(instsId, rg::Access::AccelerationStructureBuildInput);
            tlasScratchId = pass.write(tlasScratchId, rg::Access::AccelerationStructureScratch);
            tlasId = pass.write(tlasId, rg::Access::AccelerationStructureWrite);
        }
        {
            const std::uint32_t groups = (params.rayCount + 63U) / 64U;
            auto pass = g.addPass("trace_sphere", QueueType::Graphics,
                                  [pipeline, params, groups](rg::PassContext& context) {
                                      context.commands().bindPipeline(pipeline);
                                      context.commands().pushConstants(params);
                                      context.commands().dispatch(groups, 1, 1);
                                  });
            pass.read(tlasId, rg::Access::AccelerationStructureRead, rg::ShaderStages::Compute);
            pass.read(raysId, rg::Access::StorageRead, rg::ShaderStages::Compute);
            outId = pass.write(outId, rg::Access::StorageWrite, rg::ShaderStages::Compute);
        }
        test::exportToHost(g, outId);
        return outId;
    });

    const auto gpuHits = test::readback<RayHitOutput>(*device, hitBuffer);
    REQUIRE(gpuHits.size() == diagnosticRays.size());

    const ComparisonResult result = compareHits(sphere, diagnosticRays, gpuHits);
    if (!result.failingIndices.empty()) {
        dumpMismatchReport(device->adapter(), sphere, diagnosticRays, gpuHits, result);
    }

    CHECK(result.outsideHitCount > 2500);
    CHECK(result.insideHitCount > 2000);
    CHECK(result.hitStatusMismatches == 0);
    CHECK(result.instanceMismatches == 0);
    CHECK(result.primitiveMismatches == 0);
    CHECK(result.frontFaceMismatches == 0);
    CHECK(result.distanceMismatches == 0);
    CHECK(result.positionMismatches == 0);
    CHECK(result.barycentricMismatches == 0);

    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

// SPDX-License-Identifier: Apache-2.0
#include "terrain_mesh.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kagami::cooker {
namespace {

constexpr float kTau = 2.0F * std::numbers::pi_v<float>;

float variation(float x, float z, float phase) {
    return (0.6F * std::sin((2.1F * x) + phase) * std::cos((3.2F * z) - phase)) +
           (0.4F * std::sin((7.0F * x) + (5.1F * z) + phase));
}

gpu::MeshVertex vertex(Vec3 p, Vec3 n, Vec3 t, float u, float v) {
    return {.position = {p.x, p.y, p.z},
            .normal = {n.x, n.y, n.z},
            .tangent = {t.x, t.y, t.z, 1.0F},
            .uv = {u, v}};
}

runtime::MeshBuffers rock(std::uint32_t depth, float phase) {
    constexpr float kPhi = std::numbers::phi_v<float>;
    using Triangle = std::array<std::uint32_t, 3>;
    std::vector<Vec3> points{
        {-1, kPhi, 0},  {1, kPhi, 0},  {-1, -kPhi, 0}, {1, -kPhi, 0}, {0, -1, kPhi},  {0, 1, kPhi},
        {0, -1, -kPhi}, {0, 1, -kPhi}, {kPhi, 0, -1},  {kPhi, 0, 1},  {-kPhi, 0, -1}, {-kPhi, 0, 1},
    };
    std::vector<Triangle> faces{
        {0, 11, 5},  {0, 5, 1},  {0, 1, 7},  {0, 7, 10}, {0, 10, 11}, {1, 5, 9}, {5, 11, 4},
        {11, 10, 2}, {10, 7, 6}, {7, 1, 8},  {3, 9, 4},  {3, 4, 2},   {3, 2, 6}, {3, 6, 8},
        {3, 8, 9},   {4, 9, 5},  {2, 4, 11}, {6, 2, 10}, {8, 6, 7},   {9, 8, 1},
    };
    for (Vec3& p : points) {
        p = normalize(p);
    }
    // Share the midpoint across both faces of each edge. Insertion follows face order.
    for (std::uint32_t level = 0; level < depth; ++level) {
        std::unordered_map<std::uint64_t, std::uint32_t> midpoints;
        midpoints.reserve(faces.size() * 3 / 2);
        const auto midpoint = [&](std::uint32_t a, std::uint32_t b) {
            const auto key = (std::uint64_t{std::min(a, b)} << 32U) | std::max(a, b);
            const auto [entry, fresh] =
                midpoints.try_emplace(key, static_cast<std::uint32_t>(points.size()));
            if (fresh) {
                points.push_back(normalize(points[a] + points[b]));
            }
            return entry->second;
        };
        std::vector<Triangle> next;
        next.reserve(faces.size() * 4);
        for (const auto& [a, b, c] : faces) {
            const auto ab = midpoint(a, b);
            const auto bc = midpoint(b, c);
            const auto ca = midpoint(c, a);
            next.insert(next.end(), {{a, ab, ca}, {ab, b, bc}, {ca, bc, c}, {ab, bc, ca}});
        }
        faces = std::move(next);
    }

    for (Vec3& p : points) {
        const float r = 1.0F + (0.22F * variation(p.x + p.y, p.z, phase));
        p = {p.x * r, p.y * r * 0.72F, p.z * r};
    }
    std::vector<Vec3> normals(points.size());
    runtime::MeshBuffers mesh;
    mesh.indices.reserve(faces.size() * 3);
    mesh.vertices.reserve(points.size());
    for (const auto& [a, b, c] : faces) {
        const auto normal = cross(points[b] - points[a], points[c] - points[a]);
        for (auto const i : {a, b, c}) {
            normals[i] = normals[i] + normal;
            mesh.indices.push_back(i);
        }
    }
    for (std::size_t i = 0; i < points.size(); ++i) {
        const auto& p = points[i];
        const auto n = normalize(normals[i]);
        const auto axis = std::abs(n.x) < 0.9F ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
        mesh.vertices.push_back(vertex(p, n, normalize(axis - dot(axis, n) * n),
                                       0.5F + (0.4F * p.x), 0.5F + (0.4F * p.z)));
    }
    return mesh;
}

Vec3 surface(TerrainShape shape, float u, float v, float phase) {
    switch (shape) {
    case TerrainShape::Rock:
        break;
    case TerrainShape::Column: {
        const float angle = kTau * u;
        const float molding = std::pow(std::abs((2 * v) - 1), 12.0F);
        const float r = 0.75F + (0.22F * molding) + (0.08F * std::cos(12 * angle)) +
                        (0.03F * variation(std::cos(angle), v, phase));
        return {r * std::sin(angle), 5.0F * v, r * std::cos(angle)};
    }
    case TerrainShape::Arch: {
        const float angle = std::numbers::pi_v<float> * v;
        const float section = kTau * u;
        const float tube = 0.58F + (0.06F * variation(std::cos(section), v, phase));
        const float radius = 4.0F + (tube * std::cos(section));
        return {radius * std::cos(angle), radius * std::sin(angle), -tube * std::sin(section)};
    }
    case TerrainShape::Terrain: {
        const float x = (2 * u) - 1;
        const float z = 1 - (2 * v);
        const float edge = 16 * u * (1 - u) * v * (1 - v);
        return {50 * x, edge * 0.55F * variation(x, z, phase), 50 * z};
    }
    }
    return {};
}

} // namespace

runtime::MeshBuffers makeTerrainMesh(TerrainShape shape, std::uint32_t density,
                                     std::uint32_t seed) {
    const auto phase = static_cast<float>(seed % 65521U) * (kTau / 65521.0F);
    if (shape == TerrainShape::Rock) {
        return rock(density, phase);
    }
    const auto stride = density + 1;
    const float step = 1.0F / static_cast<float>(density);
    runtime::MeshBuffers mesh;
    mesh.vertices.reserve(std::size_t{stride} * stride);
    mesh.indices.reserve(std::size_t{6} * density * density);
    for (std::uint32_t row = 0; row < stride; ++row) {
        for (std::uint32_t col = 0; col < stride; ++col) {
            const float u = col == density ? 1.0F : static_cast<float>(col) * step;
            const float v = row == density ? 1.0F : static_cast<float>(row) * step;
            const Vec3 du = surface(shape, u + step, v, phase) - surface(shape, u - step, v, phase);
            const Vec3 dv = surface(shape, u, v + step, phase) - surface(shape, u, v - step, phase);
            mesh.vertices.push_back(
                vertex(surface(shape, u, v, phase), normalize(cross(du, dv)), normalize(du), u, v));
            if (row < density && col < density) {
                const auto a = (row * stride) + col;
                const auto b = a + 1;
                const auto c = a + stride;
                const auto d = c + 1;
                mesh.indices.insert(mesh.indices.end(), {a, b, c, b, d, c});
            }
        }
    }
    return mesh;
}

} // namespace kagami::cooker

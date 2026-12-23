// SPDX-License-Identifier: Apache-2.0
#include "mesh_tangents.hpp"

#include <kagami/core/math.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace kagami::cooker {
namespace {

[[nodiscard]] Vec3 vec(const gpu::Float3& v) {
    return {v.x, v.y, v.z};
}

/// Part of `v` orthogonal to `n`, normalized; zero when there is none.
[[nodiscard]] Vec3 tangential(const Vec3& v, const Vec3& n) {
    const Vec3 t = v - (n * dot(v, n));
    const float size = length(t);
    return size > 0.0F ? t * (1.0F / size) : Vec3{};
}

struct TextureAxes {
    Vec3 u; ///< Direction in which u grows.
    Vec3 v;
};

[[nodiscard]] std::optional<TextureAxes> textureAxes(const std::array<gpu::MeshVertex, 3>& t) {
    const Vec3 e1 = vec(t[1].position) - vec(t[0].position);
    const Vec3 e2 = vec(t[2].position) - vec(t[0].position);
    const float u1 = t[1].uv.x - t[0].uv.x;
    const float v1 = t[1].uv.y - t[0].uv.y;
    const float u2 = t[2].uv.x - t[0].uv.x;
    const float v2 = t[2].uv.y - t[0].uv.y;
    const float area = (u1 * v2) - (u2 * v1);
    if (area == 0.0F) {
        return std::nullopt;
    }
    const float side = area < 0.0F ? -1.0F : 1.0F;
    return TextureAxes{.u = ((e1 * v2) - (e2 * v1)) * side, .v = ((e2 * u1) - (e1 * u2)) * side};
}

} // namespace

std::vector<std::uint32_t> generateTangents(std::vector<gpu::MeshVertex>& vertices,
                                            std::vector<std::uint32_t>& indices) {
    const std::size_t count = vertices.size();
    std::vector<Vec3> sums(count);
    std::vector<float> signs(count, 0.0F);          // 0: no triangle yet.
    std::vector<std::uint32_t> mirrored(count, 0U); // The vertex's twin of the other sign, or 0.
    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
        const std::array<gpu::MeshVertex, 3> triangle{
            vertices[indices[i]], vertices[indices[i + 1]], vertices[indices[i + 2]]};
        const auto axes = textureAxes(triangle);
        if (!axes) {
            continue;
        }
        for (std::size_t k = 0; k < 3; ++k) {
            const gpu::MeshVertex& corner = triangle.at(k);
            const Vec3 n = vec(corner.normal);
            const Vec3 a =
                tangential(vec(triangle.at((k + 1) % 3).position) - vec(corner.position), n);
            const Vec3 b =
                tangential(vec(triangle.at((k + 2) % 3).position) - vec(corner.position), n);
            const float angle = std::acos(std::clamp(dot(a, b), -1.0F, 1.0F));
            const float sign = dot(cross(n, axes->u), axes->v) > 0.0F ? -1.0F : 1.0F;

            std::uint32_t& index = indices[i + k];
            if (signs[index] == -sign) {
                if (mirrored[index] == 0U) {
                    mirrored[index] = static_cast<std::uint32_t>(vertices.size());
                    vertices.push_back(corner);
                    sums.emplace_back();
                    signs.push_back(sign);
                    mirrored.push_back(index);
                }
                index = mirrored[index];
            }
            signs[index] = sign;
            sums[index] = sums[index] + (tangential(axes->u, n) * angle);
        }
    }
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const Vec3 t = tangential(sums[i], vec(vertices[i].normal));
        if (dot(t, t) > 0.0F) {
            vertices[i].tangent = {t.x, t.y, t.z, signs[i]};
        }
    }
    return {mirrored.begin() + static_cast<std::ptrdiff_t>(count), mirrored.end()};
}

} // namespace kagami::cooker

// SPDX-License-Identifier: Apache-2.0
// Procedural meshes and the asset library's lookups.
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <string>

namespace kagami::runtime {
namespace {

void appendQuad(MeshBuffers& mesh, const std::array<Vec3, 4>& corners, const Vec3& normal,
                const Vec3& tangent) {
    const auto base = static_cast<std::uint32_t>(mesh.vertices.size());
    constexpr std::array<gpu::Float2, 4> kUv{
        {{0.0F, 1.0F}, {1.0F, 1.0F}, {1.0F, 0.0F}, {0.0F, 0.0F}}};
    for (std::size_t i = 0; i < corners.size(); ++i) {
        mesh.vertices.push_back(gpu::MeshVertex{
            .position = {corners.at(i).x, corners.at(i).y, corners.at(i).z},
            .normal = {normal.x, normal.y, normal.z},
            .tangent = {tangent.x, tangent.y, tangent.z, 1.0F},
            .uv = kUv.at(i),
        });
    }
    // Corners run counter-clockwise seen from the normal side.
    for (const std::uint32_t i : {0U, 1U, 2U, 0U, 2U, 3U}) {
        mesh.indices.push_back(base + i);
    }
}

void appendBounds(Asset& asset, const MeshBuffers& mesh) {
    for (const gpu::MeshVertex& v : mesh.vertices) {
        asset.boundsMin = Vec3{std::min(asset.boundsMin.x, v.position.x),
                               std::min(asset.boundsMin.y, v.position.y),
                               std::min(asset.boundsMin.z, v.position.z)};
        asset.boundsMax = Vec3{std::max(asset.boundsMax.x, v.position.x),
                               std::max(asset.boundsMax.y, v.position.y),
                               std::max(asset.boundsMax.z, v.position.z)};
    }
}

} // namespace

void appendBox(MeshBuffers& mesh, const Vec3& min, const Vec3& max) {
    const Vec3& a = min;
    const Vec3& b = max;
    // +X, -X, +Y, -Y, +Z, -Z.
    appendQuad(mesh, {{{b.x, a.y, b.z}, {b.x, a.y, a.z}, {b.x, b.y, a.z}, {b.x, b.y, b.z}}},
               {1.0F, 0.0F, 0.0F}, {0.0F, 0.0F, -1.0F});
    appendQuad(mesh, {{{a.x, a.y, a.z}, {a.x, a.y, b.z}, {a.x, b.y, b.z}, {a.x, b.y, a.z}}},
               {-1.0F, 0.0F, 0.0F}, {0.0F, 0.0F, 1.0F});
    appendQuad(mesh, {{{a.x, b.y, b.z}, {b.x, b.y, b.z}, {b.x, b.y, a.z}, {a.x, b.y, a.z}}},
               {0.0F, 1.0F, 0.0F}, {1.0F, 0.0F, 0.0F});
    appendQuad(mesh, {{{a.x, a.y, a.z}, {b.x, a.y, a.z}, {b.x, a.y, b.z}, {a.x, a.y, b.z}}},
               {0.0F, -1.0F, 0.0F}, {1.0F, 0.0F, 0.0F});
    appendQuad(mesh, {{{a.x, a.y, b.z}, {b.x, a.y, b.z}, {b.x, b.y, b.z}, {a.x, b.y, b.z}}},
               {0.0F, 0.0F, 1.0F}, {1.0F, 0.0F, 0.0F});
    appendQuad(mesh, {{{b.x, a.y, a.z}, {a.x, a.y, a.z}, {a.x, b.y, a.z}, {b.x, b.y, a.z}}},
               {0.0F, 0.0F, -1.0F}, {-1.0F, 0.0F, 0.0F});
}

MeshBuffers makeSphere(float radius, std::uint32_t rings, std::uint32_t segments) {
    MeshBuffers mesh;
    for (std::uint32_t r = 0; r <= rings; ++r) {
        const float v = static_cast<float>(r) / static_cast<float>(rings);
        const float theta = v * kPi;
        for (std::uint32_t s = 0; s <= segments; ++s) {
            const float u = static_cast<float>(s) / static_cast<float>(segments);
            const float phi = u * 2.0F * kPi;
            const Vec3 n{std::sin(theta) * std::cos(phi), std::cos(theta),
                         -std::sin(theta) * std::sin(phi)};
            mesh.vertices.push_back(gpu::MeshVertex{
                .position = {n.x * radius, n.y * radius, n.z * radius},
                .normal = {n.x, n.y, n.z},
                .tangent = {-std::sin(phi), 0.0F, -std::cos(phi), 1.0F},
                .uv = {u, v},
            });
        }
    }
    const std::uint32_t stride = segments + 1;
    for (std::uint32_t r = 0; r < rings; ++r) {
        for (std::uint32_t s = 0; s < segments; ++s) {
            const std::uint32_t i0 = (r * stride) + s;
            const std::uint32_t i1 = i0 + stride;
            // The pole rows collapse to one point, so each polar cell has one triangle with area.
            if (r != 0) {
                mesh.indices.insert(mesh.indices.end(), {i0, i1, i0 + 1});
            }
            if (r + 1 != rings) {
                mesh.indices.insert(mesh.indices.end(), {i0 + 1, i1, i1 + 1});
            }
        }
    }
    return mesh;
}

MeshBuffers makePlane(float size) {
    MeshBuffers mesh;
    const float h = size * 0.5F;
    appendQuad(mesh, {{{-h, 0.0F, h}, {h, 0.0F, h}, {h, 0.0F, -h}, {-h, 0.0F, -h}}},
               {0.0F, 1.0F, 0.0F}, {1.0F, 0.0F, 0.0F});
    return mesh;
}

MeshBuffers makePanel() {
    MeshBuffers mesh;
    appendQuad(
        mesh,
        {{{0.5F, -0.5F, 0.0F}, {-0.5F, -0.5F, 0.0F}, {-0.5F, 0.5F, 0.0F}, {0.5F, 0.5F, 0.0F}}},
        {0.0F, 0.0F, -1.0F}, {-1.0F, 0.0F, 0.0F});
    return mesh;
}

MeshBuffers makePrism(float side, float length) {
    MeshBuffers mesh;
    const float h = side * 0.5F;
    const float apex = side * std::numbers::sqrt3_v<float> * 0.5F;
    const float zf = length * 0.5F;
    const float zb = -zf;
    const float c = std::numbers::sqrt3_v<float> * 0.5F;
    appendQuad(mesh, {{{-h, 0.0F, zb}, {h, 0.0F, zb}, {h, 0.0F, zf}, {-h, 0.0F, zf}}},
               {0.0F, -1.0F, 0.0F}, {1.0F, 0.0F, 0.0F});
    appendQuad(mesh, {{{h, 0.0F, zf}, {h, 0.0F, zb}, {0.0F, apex, zb}, {0.0F, apex, zf}}},
               {c, 0.5F, 0.0F}, {0.0F, 0.0F, -1.0F});
    appendQuad(mesh, {{{-h, 0.0F, zb}, {-h, 0.0F, zf}, {0.0F, apex, zf}, {0.0F, apex, zb}}},
               {-c, 0.5F, 0.0F}, {0.0F, 0.0F, 1.0F});
    // End caps, counter-clockwise seen from outside.
    for (const float z : {zf, zb}) {
        const float sign = z > 0.0F ? 1.0F : -1.0F;
        const auto base = static_cast<std::uint32_t>(mesh.vertices.size());
        const std::array<gpu::Float3, 3> corners{{{-h, 0.0F, z}, {h, 0.0F, z}, {0.0F, apex, z}}};
        constexpr std::array<gpu::Float2, 3> kUv{{{0.0F, 1.0F}, {1.0F, 1.0F}, {0.5F, 0.0F}}};
        for (std::size_t i = 0; i < corners.size(); ++i) {
            mesh.vertices.push_back(gpu::MeshVertex{.position = corners.at(i),
                                                    .normal = {0.0F, 0.0F, sign},
                                                    .tangent = {1.0F, 0.0F, 0.0F, 1.0F},
                                                    .uv = kUv.at(i)});
        }
        for (const std::uint32_t i :
             sign > 0.0F ? std::array{0U, 1U, 2U} : std::array{0U, 2U, 1U}) {
            mesh.indices.push_back(base + i);
        }
    }
    return mesh;
}

MeshBuffers makeRoom(const RoomDesc& desc) {
    MeshBuffers mesh;
    const float hx = desc.interior.x * 0.5F;
    const float hz = desc.interior.z * 0.5F;
    const float y = desc.interior.y;
    const float t = desc.wallThickness;
    appendBox(mesh, {-hx - t, -t, -hz - t}, {hx + t, 0.0F, hz + t}); // Floor.
    appendBox(mesh, {-hx - t, y, -hz - t}, {hx + t, y + t, hz + t}); // Ceiling.
    appendBox(mesh, {-hx - t, 0.0F, -hz}, {-hx, y, hz});             // -X wall.
    appendBox(mesh, {hx, 0.0F, -hz}, {hx + t, y, hz});               // +X wall.
    appendBox(mesh, {-hx - t, 0.0F, hz}, {hx + t, y, hz + t});       // +Z wall.
    // -Z wall: four slabs around the window opening.
    const float wx = desc.windowSize.x * 0.5F;
    const float sill = desc.windowSill;
    const float top = sill + desc.windowSize.y;
    const float z0 = -hz - t;
    const float z1 = -hz;
    appendBox(mesh, {-hx - t, 0.0F, z0}, {-wx, y, z1});
    appendBox(mesh, {wx, 0.0F, z0}, {hx + t, y, z1});
    appendBox(mesh, {-wx, 0.0F, z0}, {wx, sill, z1});
    appendBox(mesh, {-wx, top, z0}, {wx, y, z1});
    return mesh;
}

Result<renderer::MeshId> uploadMesh(renderer::Renderer& renderer, const MeshBuffers& mesh,
                                    std::string_view name) {
    const MeshletSet meshlets = buildMeshlets(mesh.vertices, mesh.indices);
    return renderer.addMesh(renderer::MeshData{.vertices = mesh.vertices,
                                               .indices = mesh.indices,
                                               .meshlets = meshlets.meshlets,
                                               .meshletVertices = meshlets.vertices,
                                               .meshletTriangles = meshlets.triangles,
                                               .name = name});
}

Result<std::uint32_t> AssetLibrary::addMesh(renderer::Renderer& renderer, std::string_view name,
                                            const MeshBuffers& mesh,
                                            const renderer::MaterialDesc& material) {
    auto meshId = uploadMesh(renderer, mesh, name);
    if (!meshId) {
        return std::unexpected(meshId.error());
    }
    auto materialId = renderer.addMaterial(material);
    if (!materialId) {
        const Result<void> removed = renderer.removeMesh(*meshId);
        KAGAMI_ASSERT(removed.has_value(), "failed to remove freshly uploaded mesh");
        return std::unexpected(materialId.error());
    }
    constexpr float kInf = std::numeric_limits<float>::infinity();
    Asset asset{.guid = deriveGuid(Guid{}, name),
                .name = std::string(name),
                .parts = {AssetPart{.mesh = *meshId, .material = *materialId}},
                .boundsMin = {kInf, kInf, kInf},
                .boundsMax = {-kInf, -kInf, -kInf},
                .version = {}};
    appendBounds(asset, mesh);
    return append(std::move(asset));
}

std::optional<std::uint32_t> AssetLibrary::find(std::string_view name) const {
    const auto it = std::ranges::find(assets_, name, &Asset::name);
    if (it == assets_.end()) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(it - assets_.begin());
}

std::optional<std::uint32_t> AssetLibrary::find(const Guid& guid) const {
    const auto it = byGuid_.find(guid);
    return it != byGuid_.end() ? std::optional(it->second) : std::nullopt;
}

} // namespace kagami::runtime

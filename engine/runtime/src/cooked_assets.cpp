// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/assert.hpp>
#include <kagami/core/binary_io.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <meshoptimizer.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <ranges>
#include <type_traits>

namespace kagami::runtime {
namespace {

/// Raw little-endian array (GPU structs and index lists).
template <typename T>
void writeArray(BinaryWriter& out, const std::vector<T>& values) {
    static_assert(std::is_trivially_copyable_v<T>);
    out.bytes(std::as_bytes(std::span(values)));
}

template <typename T>
bool readArray(BinaryReader& in, std::uint32_t count, std::vector<T>& values) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (std::size_t{count} > in.remaining() / sizeof(T)) {
        in.fail();
        return false;
    }
    const std::span<const std::byte> bytes = in.bytes(std::size_t{count} * sizeof(T));
    values.resize(count);
    std::memcpy(values.data(), bytes.data(), bytes.size());
    return in.ok();
}

/// Schema records through the generated serializers; `info` is T's reflection table.
template <typename T>
bool readRecords(BinaryReader& in, std::uint32_t count, const reflect::TypeInfo& info,
                 std::vector<T>& values) {
    if (count > in.remaining() / reflect::serializedSize(info)) {
        in.fail();
        return false;
    }
    values.resize(count);
    for (T& value : values) {
        cooked::read(in, value);
    }
    return in.ok();
}

bool rangesValid(const CookedMesh& mesh) {
    const auto vertexCount = static_cast<std::uint32_t>(mesh.vertices.size());
    const auto inRange = [](std::uint32_t offset, std::uint32_t count, std::size_t size) {
        return std::size_t{offset} + count <= size;
    };
    const auto indicesValid = [vertexCount](const std::vector<std::uint32_t>& indices) {
        return indices.size() % 3 == 0 &&
               std::ranges::all_of(indices,
                                   [vertexCount](std::uint32_t i) { return i < vertexCount; });
    };
    return !mesh.meshlets.meshlets.empty() && indicesValid(mesh.indices) && !mesh.indices.empty() &&
           indicesValid(mesh.clusterIndices) && indicesValid(mesh.blasLodIndices) &&
           std::ranges::all_of(mesh.meshlets.vertices,
                               [vertexCount](std::uint32_t i) { return i < vertexCount; }) &&
           std::ranges::all_of(
               mesh.meshlets.meshlets,
               [&](const gpu::Meshlet& m) {
                   if (m.vertexCount > gpu::kMeshletMaxVertices ||
                       m.triangleCount > gpu::kMeshletMaxTriangles ||
                       !inRange(m.vertexOffset, m.vertexCount, mesh.meshlets.vertices.size()) ||
                       !inRange(m.triangleOffset, m.triangleCount,
                                mesh.meshlets.triangles.size())) {
                       return false;
                   }
                   for (std::uint32_t t = 0; t < m.triangleCount; ++t) {
                       const std::uint32_t packed = mesh.meshlets.triangles[m.triangleOffset + t];
                       if ((packed & 0xffU) >= m.vertexCount ||
                           ((packed >> 8U) & 0xffU) >= m.vertexCount ||
                           ((packed >> 16U) & 0xffU) >= m.vertexCount) {
                           return false;
                       }
                   }
                   return true;
               }) &&
           std::ranges::all_of(mesh.clusters,
                               [&](const cooked::Cluster& c) {
                                   return c.indexCount % 3 == 0 &&
                                          inRange(c.indexOffset, c.indexCount,
                                                  mesh.clusterIndices.size());
                               }) &&
           std::ranges::all_of(mesh.blasLods, [&](const cooked::BlasLod& l) {
               return l.indexCount % 3 == 0 &&
                      inRange(l.indexOffset, l.indexCount, mesh.blasLodIndices.size());
           });
}

} // namespace

MeshletSet buildMeshlets(std::span<const gpu::MeshVertex> vertices,
                         std::span<const std::uint32_t> indices) {
    const std::size_t indexCount = indices.size();
    if (vertices.empty() || indexCount == 0 || indexCount % 3 != 0) {
        return {};
    }
    const float* positions = &vertices[0].position.x;
    const std::size_t bound =
        meshopt_buildMeshletsBound(indexCount, gpu::kMeshletMaxVertices, gpu::kMeshletMaxTriangles);
    std::vector<meshopt_Meshlet> meshlets(bound);
    std::vector<std::uint32_t> meshletVertices(indexCount);
    std::vector<std::uint8_t> meshletTriangles(indexCount);
    const std::size_t meshletCount = meshopt_buildMeshlets(
        meshlets.data(), meshletVertices.data(), meshletTriangles.data(), indices.data(),
        indexCount, positions, vertices.size(), sizeof(gpu::MeshVertex), gpu::kMeshletMaxVertices,
        gpu::kMeshletMaxTriangles, 0.25F);
    meshlets.resize(meshletCount);

    MeshletSet out;
    out.meshlets.reserve(meshletCount);
    for (const meshopt_Meshlet& m : meshlets) {
        meshopt_optimizeMeshlet(&meshletVertices[m.vertex_offset],
                                &meshletTriangles[m.triangle_offset], m.triangle_count,
                                m.vertex_count);
        const meshopt_Bounds b = meshopt_computeMeshletBounds(
            &meshletVertices[m.vertex_offset], &meshletTriangles[m.triangle_offset],
            m.triangle_count, positions, vertices.size(), sizeof(gpu::MeshVertex));
        out.meshlets.push_back(
            gpu::Meshlet{.center = {b.center[0], b.center[1], b.center[2]},
                         .radius = b.radius,
                         .coneApex = {b.cone_apex[0], b.cone_apex[1], b.cone_apex[2]},
                         .coneCutoff = b.cone_cutoff,
                         .coneAxis = {b.cone_axis[0], b.cone_axis[1], b.cone_axis[2]},
                         .vertexOffset = m.vertex_offset,
                         .triangleOffset = static_cast<std::uint32_t>(out.triangles.size()),
                         .vertexCount = m.vertex_count,
                         .triangleCount = m.triangle_count,
                         .padding = 0});
        for (std::uint32_t t = 0; t < m.triangle_count; ++t) {
            const std::size_t first = std::size_t{m.triangle_offset} + (3 * std::size_t{t});
            out.triangles.push_back(std::uint32_t{meshletTriangles[first]} |
                                    (std::uint32_t{meshletTriangles[first + 1]} << 8U) |
                                    (std::uint32_t{meshletTriangles[first + 2]} << 16U));
        }
    }
    const meshopt_Meshlet& last = meshlets.back();
    meshletVertices.resize(std::size_t{last.vertex_offset} + last.vertex_count);
    out.vertices = std::move(meshletVertices);
    return out;
}

std::vector<std::byte> writeCookedMesh(const CookedMesh& mesh) {
    BinaryWriter out;
    cooked::write(
        out, cooked::FileHeader{.magic = cooked::kMeshMagic, .version = cooked::kSchemaVersion});
    const auto count = [](const auto& values) { return static_cast<std::uint32_t>(values.size()); };
    cooked::write(out, cooked::MeshHeader{
                           .boundsMin = mesh.boundsMin,
                           .boundsMax = mesh.boundsMax,
                           .vertexCount = count(mesh.vertices),
                           .indexCount = count(mesh.indices),
                           .meshletCount = count(mesh.meshlets.meshlets),
                           .meshletVertexCount = count(mesh.meshlets.vertices),
                           .meshletTriangleCount = count(mesh.meshlets.triangles),
                           .clusterCount = count(mesh.clusters),
                           .clusterIndexCount = count(mesh.clusterIndices),
                           .blasLodCount = count(mesh.blasLods),
                           .blasLodIndexCount = count(mesh.blasLodIndices),
                       });
    writeArray(out, mesh.vertices);
    writeArray(out, mesh.indices);
    writeArray(out, mesh.meshlets.meshlets);
    writeArray(out, mesh.meshlets.vertices);
    writeArray(out, mesh.meshlets.triangles);
    for (const cooked::Cluster& cluster : mesh.clusters) {
        cooked::write(out, cluster);
    }
    writeArray(out, mesh.clusterIndices);
    for (const cooked::BlasLod& lod : mesh.blasLods) {
        cooked::write(out, lod);
    }
    writeArray(out, mesh.blasLodIndices);
    return out.take();
}

Result<CookedMesh> readCookedMesh(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    cooked::FileHeader file;
    cooked::read(in, file);
    if (!in.ok() || file.magic != cooked::kMeshMagic || file.version != cooked::kSchemaVersion) {
        return makeError(ErrorCode::InvalidArgument,
                         "not a .kmesh of this cooker version (re-cook the source)");
    }
    cooked::MeshHeader header;
    cooked::read(in, header);
    CookedMesh mesh{.boundsMin = header.boundsMin, .boundsMax = header.boundsMax};
    const bool read =
        readArray(in, header.vertexCount, mesh.vertices) &&
        readArray(in, header.indexCount, mesh.indices) &&
        readArray(in, header.meshletCount, mesh.meshlets.meshlets) &&
        readArray(in, header.meshletVertexCount, mesh.meshlets.vertices) &&
        readArray(in, header.meshletTriangleCount, mesh.meshlets.triangles) &&
        readRecords(in, header.clusterCount, cooked::reflection::kClusterInfo, mesh.clusters) &&
        readArray(in, header.clusterIndexCount, mesh.clusterIndices) &&
        readRecords(in, header.blasLodCount, cooked::reflection::kBlasLodInfo, mesh.blasLods) &&
        readArray(in, header.blasLodIndexCount, mesh.blasLodIndices);
    if (!read || in.remaining() != 0 || !rangesValid(mesh)) {
        return makeError(ErrorCode::InvalidArgument, "corrupt .kmesh");
    }
    return mesh;
}

Result<void> validateToon(const cooked::ToonMaterial& toon) {
    const auto finite = [](float v) { return std::isfinite(v); };
    const auto unit = [](float v) { return v >= 0.0F && v <= 1.0F; };
    const auto color = [](const Vec3& c) {
        return std::isfinite(c.x) && std::isfinite(c.y) && std::isfinite(c.z) && c.x >= 0.0F &&
               c.y >= 0.0F && c.z >= 0.0F;
    };
    const bool valid = color(toon.shadeColor) && color(toon.rimColor) &&
                       toon.shadingShift >= -1.0F && toon.shadingShift <= 1.0F &&
                       unit(toon.shadingToony) && finite(toon.shadingShiftTextureScale) &&
                       unit(toon.giEqualization) && unit(toon.rimLightingMix) &&
                       finite(toon.rimFresnelPower) && toon.rimFresnelPower >= 0.0F &&
                       finite(toon.rimLift);
    if (!valid) {
        return makeError(ErrorCode::InvalidArgument,
                         "toon colors must be finite and >= 0, shadingShift in [-1, 1], "
                         "shadingToony, giEqualization and rimLightingMix in [0, 1], "
                         "rimFresnelPower >= 0 and every factor finite");
    }
    return {};
}

std::vector<std::byte> writeCookedModel(const CookedModel& model) {
    BinaryWriter out;
    cooked::write(
        out, cooked::FileHeader{.magic = cooked::kModelMagic, .version = cooked::kSchemaVersion});
    cooked::write(out, cooked::ModelHeader{
                           .boundsMin = model.boundsMin,
                           .boundsMax = model.boundsMax,
                           .materialCount = static_cast<std::uint32_t>(model.materials.size()),
                           .partCount = static_cast<std::uint32_t>(model.parts.size()),
                           .toonCount = static_cast<std::uint32_t>(model.toon.size())});
    for (const cooked::Material& material : model.materials) {
        cooked::write(out, material);
    }
    for (const cooked::Part& part : model.parts) {
        cooked::write(out, part);
    }
    for (const cooked::ToonMaterial& toon : model.toon) {
        cooked::write(out, toon);
    }
    return out.take();
}

Result<CookedModel> readCookedModel(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    cooked::FileHeader file;
    cooked::read(in, file);
    if (!in.ok() || file.magic != cooked::kModelMagic || file.version != cooked::kSchemaVersion) {
        return makeError(ErrorCode::InvalidArgument,
                         "not a .kmodel of this cooker version (re-cook the source)");
    }
    cooked::ModelHeader header;
    cooked::read(in, header);
    CookedModel model{.boundsMin = header.boundsMin, .boundsMax = header.boundsMax};
    const bool read =
        readRecords(in, header.materialCount, cooked::reflection::kMaterialInfo, model.materials) &&
        readRecords(in, header.partCount, cooked::reflection::kPartInfo, model.parts) &&
        readRecords(in, header.toonCount, cooked::reflection::kToonMaterialInfo, model.toon);
    const auto toonValid = [&](std::size_t i) {
        const cooked::ToonMaterial& toon = model.toon[i];
        return toon.material < model.materials.size() &&
               (i == 0 || model.toon[i - 1].material < toon.material) && validateToon(toon);
    };
    const bool valid = read && in.remaining() == 0 && !model.parts.empty() &&
                       std::ranges::all_of(model.parts,
                                           [&](const cooked::Part& part) {
                                               return part.material < model.materials.size() &&
                                                      !part.mesh.isNull();
                                           }) &&
                       std::ranges::all_of(std::views::iota(std::size_t{0}, model.toon.size()),
                                           toonValid);
    if (!valid) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("corrupt .kmodel: read={} remaining={} materials={} parts={}",
                                     read, in.remaining(), model.materials.size(),
                                     model.parts.size()));
    }
    return model;
}

namespace {

constexpr std::size_t kLightProfileBytes =
    std::size_t{cooked::kLightProfileWidth} * cooked::kLightProfileHeight * sizeof(std::uint16_t);

} // namespace

std::vector<std::byte> writeCookedLightProfile(const CookedLightProfile& profile) {
    KAGAMI_ASSERT(profile.texels.size() == kLightProfileBytes, "light profile size");
    BinaryWriter out;
    cooked::write(out, cooked::FileHeader{.magic = cooked::kLightProfileMagic,
                                          .version = cooked::kSchemaVersion});
    cooked::write(out, cooked::LightProfileHeader{.peakCandela = profile.peakCandela,
                                                  .solidAngle = profile.solidAngle});
    out.bytes(profile.texels);
    return out.take();
}

Result<CookedLightProfile> readCookedLightProfile(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    cooked::FileHeader file;
    cooked::read(in, file);
    if (!in.ok() || file.magic != cooked::kLightProfileMagic ||
        file.version != cooked::kSchemaVersion) {
        return makeError(ErrorCode::InvalidArgument,
                         "not a .kies of this cooker version (re-cook the source)");
    }
    cooked::LightProfileHeader header;
    cooked::read(in, header);
    const std::span<const std::byte> texels = in.bytes(kLightProfileBytes);
    if (!in.ok() || in.remaining() != 0 || !(header.peakCandela > 0.0F) ||
        !(header.solidAngle > 0.0F)) {
        return makeError(ErrorCode::InvalidArgument, "corrupt .kies");
    }
    return CookedLightProfile{.peakCandela = header.peakCandela,
                              .solidAngle = header.solidAngle,
                              .texels = {texels.begin(), texels.end()}};
}

} // namespace kagami::runtime

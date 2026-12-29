// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/assert.hpp>
#include <kagami/core/binary_io.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <meshoptimizer.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <ranges>
#include <span>
#include <type_traits>

namespace kagami::runtime {
namespace {

/// Raw little-endian array (GPU structs and index lists).
template <typename T>
void writeArray(BinaryWriter& out, std::span<const T> values) {
    static_assert(std::is_trivially_copyable_v<T>);
    out.bytes(std::as_bytes(values));
}

/// Appends `count` raw elements to `values`.
template <typename T>
bool readArray(BinaryReader& in, std::size_t count, std::vector<T>& values) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (count > in.remaining() / sizeof(T)) {
        in.fail();
        return false;
    }
    const std::span<const std::byte> bytes = in.bytes(count * sizeof(T));
    if (bytes.empty()) {
        return in.ok(); // memcpy must not see the null data() of an empty vector
    }
    const std::size_t first = values.size();
    values.resize(first + count);
    std::memcpy(std::span(values).subspan(first).data(), bytes.data(), bytes.size());
    return in.ok();
}

/// The first `coarse` elements of `values` (the coarse page), or the rest.
template <typename T>
std::span<const T> page(const std::vector<T>& values, std::uint32_t coarse, bool fine) {
    const std::span<const T> all(values);
    return fine ? all.subspan(coarse) : all.first(coarse);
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

bool inRange(std::uint32_t offset, std::uint32_t count, std::size_t size) {
    return std::size_t{offset} + count <= size;
}

bool indicesBelow(std::span<const std::uint32_t> indices, std::uint32_t limit) {
    return std::ranges::all_of(indices, [limit](std::uint32_t i) { return i < limit; });
}

/// Meshlet `m` lies inside the given stream prefix (coarse) or suffix (fine), its local
/// triangles index its own vertices, and its vertices are below `vertexLimit`.
bool meshletValid(const CookedMesh& mesh, const gpu::Meshlet& m, bool coarse) {
    const MeshletSet& set = mesh.meshlets;
    const std::uint32_t vertexBegin = coarse ? 0 : mesh.coarseMeshletVertexCount;
    const std::size_t vertexEnd = coarse ? mesh.coarseMeshletVertexCount : set.vertices.size();
    const std::uint32_t triangleBegin = coarse ? 0 : mesh.coarseMeshletTriangleCount;
    const std::size_t triangleEnd = coarse ? mesh.coarseMeshletTriangleCount : set.triangles.size();
    if (m.vertexCount == 0 || m.triangleCount == 0 || m.vertexCount > gpu::kMeshletMaxVertices ||
        m.triangleCount > gpu::kMeshletMaxTriangles || m.vertexOffset < vertexBegin ||
        !inRange(m.vertexOffset, m.vertexCount, vertexEnd) || m.triangleOffset < triangleBegin ||
        !inRange(m.triangleOffset, m.triangleCount, triangleEnd)) {
        return false;
    }
    const auto vertexLimit =
        coarse ? mesh.coarseVertexCount : static_cast<std::uint32_t>(mesh.vertices.size());
    if (!indicesBelow(std::span(set.vertices).subspan(m.vertexOffset, m.vertexCount),
                      vertexLimit)) {
        return false;
    }
    return std::ranges::all_of(std::span(set.triangles).subspan(m.triangleOffset, m.triangleCount),
                               [&](std::uint32_t packed) {
                                   return (packed & 0xffU) < m.vertexCount &&
                                          ((packed >> 8U) & 0xffU) < m.vertexCount &&
                                          ((packed >> 16U) & 0xffU) < m.vertexCount;
                               });
}

bool levelsValid(const CookedMesh& mesh) {
    const auto& begin = mesh.levelBegin;
    if (begin.front() != 0 || begin.back() != mesh.clusters.size() ||
        !std::ranges::is_sorted(begin)) {
        return false;
    }
    for (std::uint32_t level = 0; level < cooked::kMaxClusterLevels; ++level) {
        for (std::uint32_t i = begin[level]; i < begin[level + 1]; ++i) {
            if (mesh.clusters[i].level != level) {
                return false;
            }
        }
    }
    return true;
}

bool influencesValid(const CookedMesh& mesh) {
    const auto normalized = [](const gpu::SkinInfluence& v) {
        return (v.weights.x & 0xffffU) + (v.weights.x >> 16U) + (v.weights.y & 0xffffU) +
                   (v.weights.y >> 16U) ==
               0xffffU;
    };
    return mesh.influences.empty() || (mesh.influences.size() == mesh.vertices.size() &&
                                       std::ranges::all_of(mesh.influences, normalized));
}

bool rangesValid(const CookedMesh& mesh) {
    const auto vertexCount = static_cast<std::uint32_t>(mesh.vertices.size());
    const MeshletSet& set = mesh.meshlets;
    const bool counts = mesh.coarseVertexCount <= vertexCount &&
                        mesh.coarseMeshletVertexCount <= set.vertices.size() &&
                        mesh.coarseMeshletTriangleCount <= set.triangles.size() &&
                        mesh.coarseBlasLodIndexCount <= mesh.blasLodIndices.size() &&
                        !set.meshlets.empty() && mesh.clusters.size() == set.meshlets.size() &&
                        !mesh.indices.empty() && mesh.indices.size() % 3 == 0 &&
                        indicesBelow(mesh.indices, vertexCount);
    if (!counts || !levelsValid(mesh) || !influencesValid(mesh)) {
        return false;
    }
    const std::span<const std::uint32_t> blas(mesh.blasLodIndices);
    return indicesBelow(blas.first(mesh.coarseBlasLodIndexCount), mesh.coarseVertexCount) &&
           indicesBelow(blas.subspan(mesh.coarseBlasLodIndexCount), vertexCount) &&
           std::ranges::all_of(set.meshlets,
                               [&](const gpu::Meshlet& m) {
                                   return meshletValid(
                                       mesh, m, m.triangleOffset < mesh.coarseMeshletTriangleCount);
                               }) &&
           std::ranges::all_of(mesh.blasLods, [&](const cooked::BlasLod& l) {
               return l.indexCount % 3 == 0 && l.indexCount > 0 &&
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

std::vector<renderer::BlasLodData> blasLods(const CookedMesh& mesh) {
    std::vector<renderer::BlasLodData> out;
    out.reserve(mesh.blasLods.size());
    for (const cooked::BlasLod& lod : mesh.blasLods) {
        out.push_back(renderer::BlasLodData{
            .indices = std::span(mesh.blasLodIndices).subspan(lod.indexOffset, lod.indexCount),
            .error = lod.error});
    }
    return out;
}

std::vector<gpu::ClusterLod> clusterLods(const CookedMesh& mesh) {
    std::vector<gpu::ClusterLod> out;
    out.reserve(mesh.clusters.size());
    for (const cooked::Cluster& c : mesh.clusters) {
        out.push_back(
            gpu::ClusterLod{.center = {c.center.x, c.center.y, c.center.z},
                            .radius = c.radius,
                            .parentCenter = {c.parentCenter.x, c.parentCenter.y, c.parentCenter.z},
                            .parentRadius = c.parentRadius,
                            .error = c.error,
                            .parentError = c.parentError});
    }
    return out;
}

MeshletSet lod0Meshlets(const CookedMesh& mesh) {
    MeshletSet out;
    for (std::uint32_t i = 0; i < mesh.levelBegin[1]; ++i) {
        gpu::Meshlet m = mesh.meshlets.meshlets[i];
        const auto vertices =
            std::span(mesh.meshlets.vertices).subspan(m.vertexOffset, m.vertexCount);
        const auto triangles =
            std::span(mesh.meshlets.triangles).subspan(m.triangleOffset, m.triangleCount);
        m.vertexOffset = static_cast<std::uint32_t>(out.vertices.size());
        m.triangleOffset = static_cast<std::uint32_t>(out.triangles.size());
        out.vertices.insert(out.vertices.end(), vertices.begin(), vertices.end());
        out.triangles.insert(out.triangles.end(), triangles.begin(), triangles.end());
        out.meshlets.push_back(m);
    }
    return out;
}

std::vector<std::byte> writeCookedMesh(const CookedMesh& mesh) {
    const auto count = [](const auto& values) { return static_cast<std::uint32_t>(values.size()); };
    std::array<std::vector<std::byte>, 2> pages;
    for (const bool fine : {false, true}) {
        BinaryWriter out;
        writeArray(out, page(mesh.vertices, mesh.coarseVertexCount, fine));
        writeArray(out, page(mesh.meshlets.vertices, mesh.coarseMeshletVertexCount, fine));
        writeArray(out, page(mesh.meshlets.triangles, mesh.coarseMeshletTriangleCount, fine));
        if (fine) {
            writeArray(out, std::span<const std::uint32_t>(mesh.indices));
        }
        writeArray(out, page(mesh.blasLodIndices, mesh.coarseBlasLodIndexCount, fine));
        pages[fine ? 1 : 0] = out.take();
    }
    cooked::MeshHeader header{
        .boundsMin = mesh.boundsMin,
        .boundsMax = mesh.boundsMax,
        .vertexCount = count(mesh.vertices),
        .coarseVertexCount = mesh.coarseVertexCount,
        .indexCount = count(mesh.indices),
        .clusterCount = count(mesh.clusters),
        .levelBegin = mesh.levelBegin,
        .meshletVertexCount = count(mesh.meshlets.vertices),
        .coarseMeshletVertexCount = mesh.coarseMeshletVertexCount,
        .meshletTriangleCount = count(mesh.meshlets.triangles),
        .coarseMeshletTriangleCount = mesh.coarseMeshletTriangleCount,
        .influenceCount = count(mesh.influences),
        .blasLodCount = count(mesh.blasLods),
        .blasLodIndexCount = count(mesh.blasLodIndices),
        .coarseBlasLodIndexCount = mesh.coarseBlasLodIndexCount,
        .pageOffset = {},
        .pageSize = {pages[0].size(), pages[1].size()},
    };
    // The records before the pages have a fixed size, so the first pass only measures them.
    const auto records = [&] {
        BinaryWriter out;
        cooked::write(out, cooked::FileHeader{.magic = cooked::kMeshMagic,
                                              .version = cooked::kSchemaVersion});
        cooked::write(out, header);
        for (const cooked::Cluster& cluster : mesh.clusters) {
            cooked::write(out, cluster);
        }
        writeArray(out, std::span<const gpu::Meshlet>(mesh.meshlets.meshlets));
        for (const cooked::BlasLod& lod : mesh.blasLods) {
            cooked::write(out, lod);
        }
        return out;
    };
    const std::uint64_t prefix = records().take().size();
    header.pageOffset = {prefix, prefix + pages[0].size()};
    BinaryWriter out = records();
    out.bytes(pages[0]);
    out.bytes(pages[1]);
    writeArray(out, std::span<const gpu::SkinInfluence>(mesh.influences));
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
    cooked::MeshHeader h;
    cooked::read(in, h);
    CookedMesh mesh{.boundsMin = h.boundsMin,
                    .boundsMax = h.boundsMax,
                    .levelBegin = h.levelBegin,
                    .coarseVertexCount = h.coarseVertexCount,
                    .coarseMeshletVertexCount = h.coarseMeshletVertexCount,
                    .coarseMeshletTriangleCount = h.coarseMeshletTriangleCount,
                    .coarseBlasLodIndexCount = h.coarseBlasLodIndexCount,
                    .finePageOffset = h.pageOffset[1]};
    const auto at = [&](std::uint64_t offset) {
        return in.ok() && bytes.size() - in.remaining() == offset;
    };
    const auto fine = [](std::uint32_t total, std::uint32_t coarse) {
        return std::size_t{total} - std::min(coarse, total);
    };
    const bool coarseCounts = h.coarseVertexCount <= h.vertexCount &&
                              h.coarseMeshletVertexCount <= h.meshletVertexCount &&
                              h.coarseMeshletTriangleCount <= h.meshletTriangleCount &&
                              h.coarseBlasLodIndexCount <= h.blasLodIndexCount;
    const bool read =
        coarseCounts &&
        readRecords(in, h.clusterCount, cooked::reflection::kClusterInfo, mesh.clusters) &&
        readArray(in, h.clusterCount, mesh.meshlets.meshlets) &&
        readRecords(in, h.blasLodCount, cooked::reflection::kBlasLodInfo, mesh.blasLods) &&
        at(h.pageOffset[0]) && readArray(in, h.coarseVertexCount, mesh.vertices) &&
        readArray(in, h.coarseMeshletVertexCount, mesh.meshlets.vertices) &&
        readArray(in, h.coarseMeshletTriangleCount, mesh.meshlets.triangles) &&
        readArray(in, h.coarseBlasLodIndexCount, mesh.blasLodIndices) &&
        at(h.pageOffset[0] + h.pageSize[0]) && at(h.pageOffset[1]) &&
        readArray(in, fine(h.vertexCount, h.coarseVertexCount), mesh.vertices) &&
        readArray(in, fine(h.meshletVertexCount, h.coarseMeshletVertexCount),
                  mesh.meshlets.vertices) &&
        readArray(in, fine(h.meshletTriangleCount, h.coarseMeshletTriangleCount),
                  mesh.meshlets.triangles) &&
        readArray(in, h.indexCount, mesh.indices) &&
        readArray(in, fine(h.blasLodIndexCount, h.coarseBlasLodIndexCount), mesh.blasLodIndices) &&
        at(h.pageOffset[1] + h.pageSize[1]) && readArray(in, h.influenceCount, mesh.influences);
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
    if (toon.model == cooked::ToonModel::Face && toon.faceTexture.isNull()) {
        return makeError(ErrorCode::InvalidArgument, "the face model needs a faceTexture");
    }
    const bool highlights = color(toon.primaryColor) && color(toon.secondaryColor) &&
                            finite(toon.primaryShift) && finite(toon.secondaryShift) &&
                            finite(toon.primaryExponent) && toon.primaryExponent >= 1.0F &&
                            finite(toon.secondaryExponent) && toon.secondaryExponent >= 1.0F &&
                            finite(toon.highlightShiftTextureScale);
    const bool valid =
        highlights && color(toon.shadeColor) && color(toon.rimColor) &&
        toon.shadingShift >= -1.0F && toon.shadingShift <= 1.0F && unit(toon.shadingToony) &&
        finite(toon.shadingShiftTextureScale) && unit(toon.giEqualization) &&
        unit(toon.rimLightingMix) && finite(toon.rimFresnelPower) && toon.rimFresnelPower >= 0.0F &&
        finite(toon.rimLift) && unit(toon.shadowStrength) && finite(toon.specularStrength) &&
        toon.specularStrength >= 0.0F && unit(toon.specularToony) && color(toon.outlineColor) &&
        toon.outlineWidth >= 0.0F && toon.outlineWidth <= 4.0F && color(toon.depthRimColor) &&
        toon.depthRimWidth >= 0.0F && toon.depthRimWidth <= 16.0F && unit(toon.throughHair);
    if (!valid) {
        return makeError(
            ErrorCode::InvalidArgument,
            "toon colors must be finite and >= 0, shadingShift in [-1, 1], "
            "shadingToony, giEqualization, rimLightingMix, shadowStrength, "
            "specularToony and throughHair in [0, 1], rimFresnelPower and specularStrength >= 0, "
            "highlight exponents >= 1, outlineWidth in [0, 4], depthRimWidth in "
            "[0, 16] and every factor finite");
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
                           .toonCount = static_cast<std::uint32_t>(model.toon.size()),
                           .animation = model.animation,
                           .headSkin = model.headSkin});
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
    CookedModel model{.boundsMin = header.boundsMin,
                      .boundsMax = header.boundsMax,
                      .animation = header.animation,
                      .headSkin = header.headSkin};
    const bool read =
        readRecords(in, header.materialCount, cooked::reflection::kMaterialInfo, model.materials) &&
        readRecords(in, header.partCount, cooked::reflection::kPartInfo, model.parts) &&
        readRecords(in, header.toonCount, cooked::reflection::kToonMaterialInfo, model.toon);
    const auto toonValid = [&](std::size_t i) {
        const cooked::ToonMaterial& toon = model.toon[i];
        return toon.material < model.materials.size() &&
               (i == 0 || model.toon[i - 1].material < toon.material) && validateToon(toon);
    };
    const bool valid =
        read && in.remaining() == 0 && !model.parts.empty() &&
        std::ranges::all_of(
            model.materials,
            [](std::uint32_t acoustic) {
                return acoustic < gpu::reflection::kAcousticValues.size();
            },
            &cooked::Material::acoustic) &&
        (model.headSkin == cooked::kNoSkin || !model.animation.isNull()) &&
        std::ranges::all_of(model.parts,
                            [&](const cooked::Part& part) {
                                return part.material < model.materials.size() &&
                                       !part.mesh.isNull() &&
                                       (part.skin == cooked::kNoSkin || !model.animation.isNull());
                            }) &&
        std::ranges::all_of(std::views::iota(std::size_t{0}, model.toon.size()), toonValid);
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
    if (!in.ok() || in.remaining() != 0 || !std::isfinite(header.peakCandela) ||
        header.peakCandela <= 0.0F || !std::isfinite(header.solidAngle) ||
        header.solidAngle <= 0.0F) {
        return makeError(ErrorCode::InvalidArgument, "corrupt .kies");
    }
    return CookedLightProfile{.peakCandela = header.peakCandela,
                              .solidAngle = header.solidAngle,
                              .texels = {texels.begin(), texels.end()}};
}

namespace {

constexpr std::size_t kEnvironmentCells =
    std::size_t{gpu::kEnvironmentTableWidth} * gpu::kEnvironmentTableHeight;

} // namespace

std::vector<std::byte> writeCookedEnvironment(const CookedEnvironment& environment) {
    KAGAMI_ASSERT(environment.weights.size() == kEnvironmentCells, "environment table size");
    BinaryWriter out;
    cooked::write(out, cooked::FileHeader{.magic = cooked::kEnvironmentMagic,
                                          .version = cooked::kSchemaVersion});
    cooked::write(out, cooked::EnvironmentHeader{.image = environment.image,
                                                 .radianceScale = environment.radianceScale});
    out.bytes(std::as_bytes(std::span(environment.weights)));
    return out.take();
}

Result<CookedEnvironment> readCookedEnvironment(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    cooked::FileHeader file;
    cooked::read(in, file);
    if (!in.ok() || file.magic != cooked::kEnvironmentMagic ||
        file.version != cooked::kSchemaVersion) {
        return makeError(ErrorCode::InvalidArgument,
                         "not a .kenv of this cooker version (re-cook the source)");
    }
    cooked::EnvironmentHeader header;
    cooked::read(in, header);
    const std::span<const std::byte> table = in.bytes(kEnvironmentCells * sizeof(float));
    const bool scaled = std::isfinite(header.radianceScale) && header.radianceScale > 0.0F;
    if (!in.ok() || in.remaining() != 0 || header.image.isNull() || !scaled) {
        return makeError(ErrorCode::InvalidArgument, "corrupt .kenv");
    }
    CookedEnvironment environment{.image = header.image, .radianceScale = header.radianceScale};
    environment.weights.resize(kEnvironmentCells);
    std::memcpy(environment.weights.data(), table.data(), table.size());
    double total = 0.0;
    for (const float weight : environment.weights) {
        if (!(weight >= 0.0F)) {
            return makeError(ErrorCode::InvalidArgument, "corrupt .kenv: invalid weight");
        }
        total += weight;
    }
    if (!(total > 0.0) || !std::isfinite(total)) {
        return makeError(ErrorCode::InvalidArgument, "corrupt .kenv: no usable weights");
    }
    return environment;
}

std::vector<std::byte> writeCookedMaterial(const CookedMaterial& material) {
    BinaryWriter out;
    cooked::write(out, cooked::FileHeader{.magic = cooked::kMaterialMagic,
                                          .version = cooked::kSchemaVersion});
    cooked::write(out, cooked::MaterialHeader{.hasToon = material.toon.has_value() ? 1U : 0U});
    cooked::write(out, material.material);
    if (material.toon) {
        cooked::ToonMaterial toon = *material.toon;
        toon.material = 0;
        cooked::write(out, toon);
    }
    return out.take();
}

Result<CookedMaterial> readCookedMaterial(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    cooked::FileHeader file;
    cooked::read(in, file);
    if (!in.ok() || file.magic != cooked::kMaterialMagic ||
        file.version != cooked::kSchemaVersion) {
        return makeError(ErrorCode::InvalidArgument,
                         "not a .kmat of this cooker version (re-cook the source)");
    }
    cooked::MaterialHeader header;
    cooked::read(in, header);
    if (!in.ok() || header.hasToon > 1U) {
        return makeError(ErrorCode::InvalidArgument, "corrupt .kmat");
    }
    CookedMaterial out;
    cooked::read(in, out.material);
    if (header.hasToon == 1U) {
        cooked::ToonMaterial toon;
        cooked::read(in, toon);
        if (!in.ok() || toon.material != 0) {
            return makeError(ErrorCode::InvalidArgument, "corrupt .kmat");
        }
        if (auto valid = validateToon(toon); !valid) {
            return std::unexpected(valid.error());
        }
        out.toon = toon;
    }
    if (!in.ok() || in.remaining() != 0 ||
        out.material.acoustic >= gpu::reflection::kAcousticValues.size() ||
        out.material.doubleSided > 1U) {
        return makeError(ErrorCode::InvalidArgument, "corrupt .kmat");
    }
    return out;
}

} // namespace kagami::runtime

// SPDX-License-Identifier: Apache-2.0
// Mesh resources: validation, the mesh buffer's sections (docs/geometry.md §3), the cluster LOD
// tables of a whole mesh and of its coarse page alone, and the BLAS inputs. Meshes become resident
// through the passes declared in uploads.cpp; mesh_streaming.cpp moves their fine pages.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::renderer {
namespace {

constexpr std::uint64_t kSectionAlignment = 16;
constexpr float kFloatMax = std::numeric_limits<float>::max();

[[nodiscard]] constexpr std::size_t indexOf(MeshSection section) {
    return static_cast<std::size_t>(section);
}

[[nodiscard]] Vec3 vec(const gpu::Float3& v) {
    return {v.x, v.y, v.z};
}

[[nodiscard]] bool isFine(const MeshData& data, std::size_t cluster) {
    return data.finePage && data.meshlets[cluster].triangleOffset >= data.meshletTriangles.size();
}

[[nodiscard]] bool indicesBelow(std::span<const std::uint32_t> indices, std::size_t limit) {
    return std::ranges::all_of(indices, [limit](std::uint32_t i) { return i < limit; });
}

/// The LOD0 list, or for a streamed mesh the fine page's stream lengths.
[[nodiscard]] bool trianglesValid(const MeshData& data) {
    if (!data.finePage) {
        return !data.vertices.empty() && !data.indices.empty() && data.indices.size() % 3 == 0 &&
               indicesBelow(data.indices, data.vertices.size());
    }
    const FinePage& fine = *data.finePage;
    return !data.vertices.empty() && data.indices.empty() && !data.clusterLods.empty() &&
           fine.indices != 0 && fine.indices % 3 == 0 && fine.blasLod1Indices != 0 &&
           fine.blasLod1Indices % 3 == 0;
}

[[nodiscard]] bool meshletsValid(const MeshData& data) {
    const FinePage fine = data.finePage.value_or(FinePage{});
    const auto inRange = [](std::uint32_t offset, std::uint32_t count, std::size_t begin,
                            std::size_t end) {
        return offset >= begin && std::size_t{offset} + count <= end;
    };
    const std::size_t vertices = data.meshletVertices.size();
    const std::size_t triangles = data.meshletTriangles.size();
    if (data.meshlets.empty() || !indicesBelow(data.meshletVertices, data.vertices.size())) {
        return false;
    }
    for (std::size_t i = 0; i < data.meshlets.size(); ++i) {
        const gpu::Meshlet& m = data.meshlets[i];
        const bool own = isFine(data, i);
        if (m.vertexCount > gpu::kMeshletMaxVertices ||
            m.triangleCount > gpu::kMeshletMaxTriangles ||
            !inRange(m.vertexOffset, m.vertexCount, own ? vertices : 0,
                     own ? vertices + fine.meshletVertices : vertices) ||
            !inRange(m.triangleOffset, m.triangleCount, own ? triangles : 0,
                     own ? triangles + fine.meshletTriangles : triangles)) {
            return false;
        }
    }
    return true;
}

/// Level 0 is exact: with a threshold of 0 the shaders draw the level-0 clusters without error.
[[nodiscard]] bool clusterLodsValid(const MeshData& data) {
    if (data.clusterLods.empty()) {
        return data.levelBegin.empty();
    }
    return data.clusterLods.size() == data.meshlets.size() && data.levelBegin.size() >= 2 &&
           data.levelBegin.front() == 0 && data.levelBegin.back() == data.meshlets.size() &&
           std::ranges::is_sorted(data.levelBegin) && data.levelBegin[1] != 0 &&
           std::ranges::all_of(data.clusterLods.first(data.levelBegin[1]),
                               [](const gpu::ClusterLod& c) { return c.error == 0.0F; });
}

[[nodiscard]] bool blasLodsValid(const MeshData& data) {
    if (data.finePage && data.blasLods.size() != gpu::kBlasLods - 1) {
        return false;
    }
    if (data.blasLods.size() >= gpu::kBlasLods) {
        return false;
    }
    for (std::size_t j = 0; j < data.blasLods.size(); ++j) {
        const BlasLodData& l = data.blasLods[j];
        const bool streamed = data.finePage && j + 1 < kFineBlasLods;
        if (l.indices.empty() != streamed || l.indices.size() % 3 != 0 || !std::isfinite(l.error) ||
            l.error < 0.0F || !indicesBelow(l.indices, data.vertices.size())) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] Result<void> validate(const MeshData& data) {
    const auto invalid = [&data](std::string_view what) {
        return makeError(ErrorCode::InvalidArgument,
                         std::string(what) + ": " + std::string(data.name));
    };
    if (!trianglesValid(data)) {
        return invalid("mesh needs a non-empty triangle list with indices in range");
    }
    if (!meshletsValid(data)) {
        return invalid("mesh meshlets are missing or out of range");
    }
    if (!clusterLodsValid(data)) {
        return invalid("mesh cluster LODs do not match its meshlets");
    }
    if (!blasLodsValid(data)) {
        return invalid("mesh BLAS LODs are invalid");
    }
    // An instance's task items go to one indirect draw (#216).
    if (data.meshlets.size() > std::size_t{rhi::kMaxMeshTaskGroupsX} * gpu::kTaskMeshlets) {
        return invalid("mesh has too many meshlets for one draw");
    }
    return {};
}

/// instance_cull's level ranges (docs/geometry.md §4.1): per non-empty level the error bounds.
[[nodiscard]] std::vector<gpu::LodLevel> lodLevels(std::span<const std::uint32_t> levelBegin,
                                                   std::span<const gpu::ClusterLod> clusters) {
    std::vector<gpu::LodLevel> out;
    for (std::size_t level = 0; level + 1 < levelBegin.size(); ++level) {
        const std::uint32_t first = levelBegin[level];
        const std::uint32_t end = levelBegin[level + 1];
        if (first == end) {
            continue;
        }
        gpu::LodLevel l{
            .first = first, .count = end - first, .minError = kFloatMax, .maxParentError = 0.0F};
        for (const gpu::ClusterLod& c : clusters.subspan(first, end - first)) {
            l.minError = std::min(l.minError, c.error);
            l.maxParentError = std::max(l.maxParentError, c.parentError);
        }
        out.push_back(l);
    }
    return out;
}

/// Radius around `center` holding every cluster's own and parent group sphere.
[[nodiscard]] float lodRadius(std::span<const gpu::ClusterLod> clusters, const Vec3& center) {
    float radius = 0.0F;
    for (const gpu::ClusterLod& c : clusters) {
        radius = std::max({radius, length(vec(c.center) - center) + c.radius,
                           length(vec(c.parentCenter) - center) + c.parentRadius});
    }
    return radius;
}

struct CoarseTables {
    std::vector<gpu::ClusterLod> clusters;
    std::uint32_t level0 = 0;
    float maxFineParentError = 0.0F;
    float fineRadius = 0.0F;
};

/// The streaming clamp (docs/geometry.md §4.3) as cluster LOD records: a fine cluster never
/// passes, and the finest coarse ones, those up to the first level without a fine cluster, always
/// pass their own test. Their error is negated for that, not zeroed: resolve offsets rays by it.
[[nodiscard]] CoarseTables coarseTables(const MeshData& data, const Vec3& center) {
    // Terminal clusters of finer levels have error 0, whose negation would not show.
    constexpr float kMinClamped = 1e-30F;
    CoarseTables out{.clusters = {data.clusterLods.begin(), data.clusterLods.end()}};
    std::size_t finest = 0; // the first level without a fine cluster
    for (std::size_t level = 0; level + 1 < data.levelBegin.size(); ++level) {
        for (std::uint32_t i = data.levelBegin[level]; i < data.levelBegin[level + 1]; ++i) {
            if (isFine(data, i)) {
                finest = level + 1;
                const gpu::ClusterLod& c = data.clusterLods[i];
                out.maxFineParentError = std::max(out.maxFineParentError, c.parentError);
                out.fineRadius =
                    std::max(out.fineRadius, length(vec(c.parentCenter) - center) + c.parentRadius);
                out.clusters[i].error = kFloatMax;
                out.clusters[i].parentError = 0.0F;
            }
        }
    }
    out.level0 = data.levelBegin[std::min(finest + 1, data.levelBegin.size() - 1)];
    for (std::uint32_t i = 0; i < out.level0; ++i) {
        if (!isFine(data, i)) {
            out.clusters[i].error = -std::max(out.clusters[i].error, kMinClamped);
        }
    }
    return out;
}

struct Bounds {
    Vec3 center;
    float radius = 0.0F;
};

/// instance_cull's sphere: around the AABB center, through the farthest vertex, or with a fine
/// page around every level-0 meshlet, whose vertices are not all given.
[[nodiscard]] Bounds boundsOf(const MeshData& data) {
    constexpr float kInf = std::numeric_limits<float>::infinity();
    Vec3 lo{.x = kInf, .y = kInf, .z = kInf};
    Vec3 hi{.x = -kInf, .y = -kInf, .z = -kInf};
    if (data.finePage) {
        lo = data.finePage->boundsMin;
        hi = data.finePage->boundsMax;
    } else {
        for (const gpu::MeshVertex& v : data.vertices) {
            lo = {std::min(lo.x, v.position.x), std::min(lo.y, v.position.y),
                  std::min(lo.z, v.position.z)};
            hi = {std::max(hi.x, v.position.x), std::max(hi.y, v.position.y),
                  std::max(hi.z, v.position.z)};
        }
    }
    Bounds b{.center = {0.5F * (lo.x + hi.x), 0.5F * (lo.y + hi.y), 0.5F * (lo.z + hi.z)}};
    if (data.finePage) {
        for (const gpu::Meshlet& m : data.meshlets.first(data.levelBegin[1])) {
            b.radius = std::max(b.radius, length(vec(m.center) - b.center) + m.radius);
        }
        b.radius = std::min(b.radius, length(hi - b.center));
        return b;
    }
    float radius2 = 0.0F;
    for (const gpu::MeshVertex& v : data.vertices) {
        const Vec3 d = vec(v.position) - b.center;
        radius2 = std::max(radius2, dot(d, d));
    }
    b.radius = std::sqrt(radius2);
    return b;
}

/// The mesh buffer's contents that addMesh holds: a streamed mesh's fine parts are missing.
using SectionData = std::array<std::span<const std::byte>, kMeshSections>;

/// The records addMesh derives from the cluster LODs; `coarse` only with a fine page.
struct LodTables {
    std::vector<gpu::LodLevel> levels;
    CoarseTables coarse;
    std::vector<gpu::LodLevel> coarseLevels;
};

[[nodiscard]] LodTables lodTables(const MeshData& data, const Vec3& center) {
    LodTables tables{.levels = lodLevels(data.levelBegin, data.clusterLods)};
    if (data.finePage) {
        tables.coarse = coarseTables(data, center);
        tables.coarseLevels = lodLevels(data.levelBegin, tables.coarse.clusters);
    }
    return tables;
}

[[nodiscard]] SectionData sectionData(const MeshData& data, const LodTables& tables) {
    using enum MeshSection;
    SectionData contents{};
    if (data.influences.empty()) { // else the skin pass writes the vertices that shaders read
        contents.at(indexOf(Vertices)) = std::as_bytes(data.vertices);
    }
    contents.at(indexOf(Indices)) = std::as_bytes(data.indices);
    contents.at(indexOf(Meshlets)) = std::as_bytes(data.meshlets);
    contents.at(indexOf(MeshletVertices)) = std::as_bytes(data.meshletVertices);
    contents.at(indexOf(MeshletTriangles)) = std::as_bytes(data.meshletTriangles);
    contents.at(indexOf(ClusterLods)) = std::as_bytes(data.clusterLods);
    contents.at(indexOf(LodLevels)) = std::as_bytes(std::span(tables.levels));
    for (std::size_t j = 0; j < data.blasLods.size(); ++j) {
        contents.at(indexOf(BlasLod1) + j) = std::as_bytes(data.blasLods[j].indices);
    }
    contents.at(indexOf(CoarseClusterLods)) = std::as_bytes(std::span(tables.coarse.clusters));
    contents.at(indexOf(CoarseLodLevels)) = std::as_bytes(std::span(tables.coarseLevels));
    return contents;
}

} // namespace

MeshPlacement placeMesh(const MeshResource& mesh, bool fine) {
    MeshPlacement at;
    for (std::size_t i = 0; i < kMeshSections; ++i) {
        const MeshResource::SectionBytes& bytes = mesh.sections.at(i);
        at.offsets.at(i) = at.size;
        at.size = alignUp(at.size + bytes.coarse + (fine ? bytes.fine : 0), kSectionAlignment);
    }
    return at;
}

void bindMesh(const rhi::Device& device, MeshResource& mesh, const MeshPlacement& at, bool fine) {
    using enum MeshSection;
    const std::uint64_t base = device.bufferAddress(mesh.buffer);
    const auto bytes = [&](MeshSection s) {
        const MeshResource::SectionBytes& b = mesh.sections.at(indexOf(s));
        return b.coarse + (fine ? b.fine : 0);
    };
    const bool clamped = mesh.paging && !fine;
    gpu::MeshRecord& record = mesh.record;
    record.vertices = base + at.at(Vertices);
    record.meshlets = base + at.at(Meshlets);
    record.meshletVertices = base + at.at(MeshletVertices);
    record.meshletTriangles = base + at.at(MeshletTriangles);
    if (record.lodLevelCount != 0) {
        record.clusterLods = base + at.at(clamped ? CoarseClusterLods : ClusterLods);
        record.lodLevels = base + at.at(clamped ? CoarseLodLevels : LodLevels);
    }
    record.level0Meshlets = clamped ? mesh.paging->coarseLevel0 : mesh.level0Meshlets;
    constexpr std::array kLists{Indices, BlasLod1, BlasLod2, BlasLod3};
    static_assert(kLists.size() == gpu::kBlasLods);
    for (std::uint32_t j = 0; j < gpu::kBlasLods; ++j) {
        // Entries without a resident list repeat LOD0's address; no instance selects them.
        const std::uint64_t size = j < mesh.blasLodCount ? bytes(kLists.at(j)) : 0;
        record.blasIndices.at(j) = base + at.at(size != 0 ? kLists.at(j) : Indices);
        mesh.blas.at(j).triangles = rhi::BlasTriangles{
            .vertexBuffer = mesh.buffer,
            .vertexOffset = at.at(Vertices),
            .vertexCount = static_cast<std::uint32_t>(bytes(Vertices) / sizeof(gpu::MeshVertex)),
            .vertexStride = sizeof(gpu::MeshVertex),
            .indexBuffer = mesh.buffer,
            .indexOffset = at.at(size != 0 ? kLists.at(j) : Indices),
            .triangleCount = static_cast<std::uint32_t>(size / sizeof(std::uint32_t) / 3)};
    }
}

namespace {

/// Sets BlasLevel::bytes of every BLAS LOD with its page resident and the build scratch they need,
/// and creates the finest resident one, which always exists: the TLAS residency falls back to it.
/// The instances of a skinned mesh have their own instead.
[[nodiscard]] Result<void> initBlas(Renderer::Impl& r, MeshResource& mesh) {
    if (mesh.skin) {
        return {};
    }
    using enum MeshSection;
    constexpr std::array kLists{Indices, BlasLod1, BlasLod2, BlasLod3};
    const auto total = [&mesh](MeshSection s) {
        const MeshResource::SectionBytes& b = mesh.sections.at(indexOf(s));
        return b.coarse + b.fine;
    };
    for (std::uint32_t j = 0; j < mesh.blasLodCount; ++j) {
        BlasLevel whole = mesh.blas.at(j);
        whole.triangles.vertexCount =
            static_cast<std::uint32_t>(total(Vertices) / sizeof(gpu::MeshVertex));
        whole.triangles.triangleCount =
            static_cast<std::uint32_t>(total(kLists.at(j)) / sizeof(std::uint32_t) / 3);
        const auto sizes = r.device->blasSizes(blasDesc(whole, mesh.name));
        if (!sizes) {
            return std::unexpected(sizes.error());
        }
        mesh.blas.at(j).bytes = sizes->storage;
        mesh.blas.at(j).buildBytes = sizes->storage;
        r.blasScratch.need = std::max(r.blasScratch.need, sizes->buildScratch);
    }
    return r.createBlas(mesh, mesh.finestBlas());
}

/// Adds the bytes of the fine page to the sections of `mesh`, whose coarse ones are set.
void addFinePage(MeshResource& mesh, const FinePage& fine, const CoarseTables& coarse) {
    using enum MeshSection;
    const auto add = [&mesh](MeshSection section, std::uint64_t bytes) {
        mesh.sections.at(indexOf(section)).fine = bytes;
        return bytes;
    };
    constexpr std::uint64_t kIndex = sizeof(std::uint32_t);
    std::uint64_t page = add(Vertices, fine.vertices * std::uint64_t{sizeof(gpu::MeshVertex)});
    page += add(MeshletVertices, fine.meshletVertices * kIndex);
    page += add(MeshletTriangles, fine.meshletTriangles * kIndex);
    page += add(Indices, fine.indices * kIndex);
    page += add(BlasLod1, fine.blasLod1Indices * kIndex);
    mesh.paging = MeshPaging{.pageBytes = page,
                             .coarseBytes = placeMesh(mesh, false).size,
                             .fullBytes = placeMesh(mesh, true).size,
                             .maxFineParentError = coarse.maxFineParentError,
                             .fineRadius = coarse.fineRadius,
                             .coarseLevel0 = coarse.level0,
                             .uploadPending = true};
}

void retainEmitterGeometry(MeshResource& mesh, std::span<const gpu::MeshVertex> vertices,
                           std::span<const std::uint32_t> indices) {
    mesh.positions.reserve(vertices.size());
    for (const gpu::MeshVertex& v : vertices) {
        mesh.positions.push_back(vec(v.position));
    }
    mesh.indices.assign(indices.begin(), indices.end());
}

/// MeshResource::boxes.
[[nodiscard]] BoxAreas boxAreasOf(const MeshData& data, float radius) {
    // Smaller triangles have about a tenth of the area and take most of the time.
    const float least = 1e-5F * radius * radius;
    BoxAreas areas{};
    for (std::size_t i = 0; i + 2 < data.indices.size(); i += 3) {
        std::array<Vec3, 3> p;
        for (std::size_t j = 0; j < 3; ++j) {
            const gpu::Float3& at = data.vertices[data.indices[i + j]].position;
            p.at(j) = {at.x, at.y, at.z};
        }
        const Vec3 a = p[1] - p[0];
        const Vec3 b = p[2] - p[0];
        if (std::max(dot(a, a), dot(b, b)) < least) {
            continue;
        }
        const float y = std::max({0.0F, a.y, b.y}) - std::min({0.0F, a.y, b.y});
        for (std::size_t k = 0; k < areas.size(); ++k) {
            const float turn = 0.5F * std::numbers::pi_v<float> * static_cast<float>(k) /
                               static_cast<float>(areas.size());
            const float c = std::cos(turn);
            const float s = std::sin(turn);
            const float ax = (c * a.x) + (s * a.z);
            const float bx = (c * b.x) + (s * b.z);
            const float az = (c * a.z) - (s * a.x);
            const float bz = (c * b.z) - (s * b.x);
            const float x = std::max({0.0F, ax, bx}) - std::min({0.0F, ax, bx});
            const float z = std::max({0.0F, az, bz}) - std::min({0.0F, az, bz});
            areas.at(k) += (x * y) + (y * z) + (z * x);
        }
    }
    return areas;
}

} // namespace

Result<void> Renderer::enableMeshEmission(MeshId id, std::span<const gpu::MeshVertex> vertices,
                                          std::span<const std::uint32_t> indices) {
    MeshResource* mesh = impl_->meshes.get(id);
    if (mesh == nullptr) {
        return makeError(ErrorCode::NotFound, "unknown mesh");
    }
    if (mesh->paging) {
        return makeError(ErrorCode::InvalidArgument, "a streamed mesh cannot emit");
    }
    if (mesh->emitterWeights || !mesh->positions.empty()) {
        return {};
    }
    const auto vertexBytes = mesh->skin
                                 ? std::uint64_t{mesh->skin->vertexCount} * sizeof(gpu::MeshVertex)
                                 : mesh->sections.at(indexOf(MeshSection::Vertices)).coarse;
    if (vertices.size_bytes() != vertexBytes ||
        indices.size() != mesh->triangleCount * std::size_t{3} ||
        !indicesBelow(indices, vertices.size())) {
        return makeError(ErrorCode::InvalidArgument, "emitter geometry does not match the mesh");
    }
    retainEmitterGeometry(*mesh, vertices, indices);
    return {};
}

Result<MeshId> Renderer::Impl::addMesh(const MeshData& data) {
    if (auto valid = validate(data); !valid) {
        return std::unexpected(valid.error());
    }
    const Bounds bounds = boundsOf(data);
    MeshResource mesh;
    mesh.name = data.name;
    mesh.boundsCenter = bounds.center;
    mesh.boxes = boxAreasOf(data, bounds.radius);
    if (!data.finePage && data.mayEmit) {
        retainEmitterGeometry(mesh, data.vertices, data.indices);
    }
    const std::size_t indexCount = data.finePage ? data.finePage->indices : data.indices.size();
    mesh.triangleCount = static_cast<std::uint32_t>(indexCount / 3);
    mesh.meshletCount = static_cast<std::uint32_t>(data.meshlets.size());
    mesh.level0Meshlets = data.clusterLods.empty() ? mesh.meshletCount : data.levelBegin[1];
    mesh.blasLodCount = static_cast<std::uint32_t>(data.blasLods.size() + 1);

    const LodTables tables = lodTables(data, bounds.center);
    const SectionData contents = sectionData(data, tables);
    for (std::size_t i = 0; i < kMeshSections; ++i) {
        mesh.sections.at(i).coarse = contents.at(i).size();
    }
    if (data.finePage) {
        addFinePage(mesh, *data.finePage, tables.coarse);
    }

    PendingBuffer skin;
    if (!data.influences.empty()) {
        auto added = addSkin(data, mesh);
        if (!added) {
            return std::unexpected(added.error());
        }
        skin = std::move(*added);
    }
    rhi::BufferHandle target;
    rhi::BufferHandle staging;
    const auto fail = [&](Error error) -> Result<MeshId> {
        for (const rhi::BufferHandle b : {staging, target, skin.staging, skin.target}) {
            device->destroyBuffer(b);
        }
        return std::unexpected(std::move(error));
    };
    const MeshPlacement at = placeMesh(mesh, false);
    auto buffer = device->createBuffer(rhi::BufferDesc{
        .size = at.size,
        // Streaming copies the coarse page into the next buffer.
        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst |
                 rhi::BufferUsage::AccelerationStructureInput |
                 (mesh.paging ? rhi::BufferUsage::TransferSrc : rhi::BufferUsage::None),
        .category = rhi::MemoryCategory::Geometry,
        .debugName = mesh.name,
        .concurrent = true});
    if (!buffer) {
        return fail(buffer.error());
    }
    target = *buffer;
    mesh.buffer = target;
    auto created = createStaging(at.size, "mesh_staging");
    if (!created) {
        return fail(created.error());
    }
    staging = *created;
    const std::span<std::byte> mapped = device->mappedBytes(staging);
    for (std::size_t i = 0; i < kMeshSections; ++i) {
        // Absent sections are empty (null data).
        std::ranges::copy(contents.at(i), mapped.subspan(at.offsets.at(i)).begin());
    }

    mesh.record =
        gpu::MeshRecord{.meshletCount = mesh.meshletCount,
                        .triangleCount = mesh.triangleCount,
                        .boundsCenter = {bounds.center.x, bounds.center.y, bounds.center.z},
                        .boundsRadius = bounds.radius,
                        .lodLevelCount = static_cast<std::uint32_t>(tables.levels.size()),
                        .lodRadius = lodRadius(data.clusterLods, bounds.center),
                        .headUp = {0.0F, 1.0F, 0.0F},
                        .headForward = {0.0F, 0.0F, 1.0F}};
    // docs/geometry.md §3.2: LOD0 is exact; coarser LODs never report a smaller error, which the
    // TLAS residency's coarsest-passing search relies on.
    float error = 0.0F;
    for (std::size_t j = 0; j < data.blasLods.size(); ++j) {
        error = std::max(error, data.blasLods[j].error);
        mesh.record.blasErrors.at(j + 1) = error;
        mesh.blas.at(j + 1).error = error;
    }
    bindMesh(*device, mesh, at, false);
    if (auto blas = initBlas(*this, mesh); !blas) {
        return fail(blas.error());
    }
    const std::uint32_t lod = mesh.finestBlas();
    const bool skinned = mesh.skin.has_value();
    const rhi::AccelerationStructureHandle blas = mesh.blas.at(lod).handle;
    auto id = meshes.emplace(std::move(mesh));
    if (!id) {
        device->destroyAccelerationStructure(blas);
        return fail(id.error());
    }
    meshOrder.push_back(*id);
    pendingBuffers.push_back(
        PendingBuffer{.staging = staging,
                      .target = target,
                      .regions = {PendingBuffer::Region{.from = staging, .size = at.size}},
                      .mesh = *id});
    if (skinned) {
        skin.mesh = *id;
        pendingBuffers.push_back(std::move(skin));
    } else {
        pendingBlas.push_back(BlasRef{.mesh = *id, .lod = lod});
    }
    return *id;
}

} // namespace kagami::renderer

// SPDX-License-Identifier: Apache-2.0
// Renderer resources: pipelines, meshes (meshlets + BLAS) and images (cooked mip chains). They
// become resident through the passes declared in uploads.cpp.

#include "history_textures.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::renderer {
namespace {

constexpr std::uint64_t kSectionAlignment = 16;

[[nodiscard]] constexpr std::uint64_t alignUp(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

[[nodiscard]] Result<std::vector<std::uint32_t>> loadSpirv(std::string_view directory,
                                                           std::string_view name) {
    const std::string path = std::string(directory) + "/" + std::string(name) + ".spv";
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return makeError(ErrorCode::NotFound, "cannot open shader " + path);
    }
    const auto size = static_cast<std::size_t>(file.tellg());
    if (size == 0 || size % sizeof(std::uint32_t) != 0) {
        return makeError(ErrorCode::Io, "malformed SPIR-V " + path);
    }
    std::vector<std::uint32_t> words(size / sizeof(std::uint32_t));
    file.seekg(0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): byte view of the word buffer.
    file.read(reinterpret_cast<char*>(words.data()), static_cast<std::streamsize>(size));
    if (!file) {
        return makeError(ErrorCode::Io, "cannot read shader " + path);
    }
    return words;
}

/// Retires the reservoir buffers and resets their entries. Returns whether any was live.
bool retireReservoirs(rhi::Device& device, std::span<HistoryBuffer> di,
                      std::span<HistoryBuffer> gi) {
    bool live = false;
    for (const std::span<HistoryBuffer> set : {di, gi}) {
        for (HistoryBuffer& entry : set) {
            live = live || entry.buffer.isValid();
            device.destroyBuffer(entry.buffer);
            entry = {};
        }
    }
    return live;
}

} // namespace

Renderer::Impl::~Impl() {
    // Destruction retires each object once the GPU passed the work submitted so far.
    releaseUploads();
    device->destroyBuffer(blasScratch);
    device->destroyBuffer(emitterTable.meshTable);
    for (const auto& [request, staging] : streaming.orphans) {
        device->destroyBuffer(staging);
    }
    for (const rhi::BufferHandle feedback : streaming.feedback) {
        device->destroyBuffer(feedback);
    }
    for (const Compaction& compaction : compactions) {
        device->destroyAccelerationStructure(compaction.source);
    }
    meshes.forEach([this](MeshId, MeshResource& mesh) {
        for (const BlasLevel& level : mesh.blas) {
            if (level.state != BlasState::Absent) {
                device->destroyAccelerationStructure(level.handle);
            }
        }
        device->destroyBuffer(mesh.buffer);
    });
    images.forEach([this](ImageId, ImageResource& image) {
        device->destroyTexture(image.texture);
        for (const rhi::BufferHandle staged : image.staged) {
            device->destroyBuffer(staged);
        }
    });
    for (const FrameSlot& slot : slots) {
        device->destroyBuffer(slot.scene);
        device->destroyBuffer(slot.emitters);
        device->destroyBuffer(slot.drawSlots);
        device->destroyBuffer(slot.tasks);
        device->destroyBuffer(slot.cullStats);
        device->destroyBuffer(slot.readback);
        device->destroyBuffer(slot.instanceStaging);
        device->destroyBuffer(slot.instanceBuffer);
        device->destroyAccelerationStructure(slot.tlas);
        device->destroyAccelerationStructure(slot.tlasTransmissive);
    }
    device->destroyBuffer(denoiserReadback);
    retireHistoryTextures(*device, history);
    retireReservoirs(*device, diHistory, giHistory);
    for (auto& set : denoiser) {
        retireHistoryTextures(*device, set);
    }
    for (auto* set :
         {&taauHistory, &translucentHistory, &translucentInstances, &translucentAnchors}) {
        retireHistoryTextures(*device, *set);
    }
    device->destroyBuffer(translucentGain.buffer);
    device->destroyBuffer(radianceCache);
    device->destroyBuffer(cacheStaging);
    device->destroyBuffer(occlusion.visibility);
    for (const rhi::BufferHandle buffer : autoExposure.histograms) {
        device->destroyBuffer(buffer);
    }
    for (const AcesBuffer& entry : aces) {
        device->destroyBuffer(entry.buffer);
    }
    device->destroyBuffer(bsdfLuts);
    device->destroySampler(sampler);
    device->destroySampler(clampSampler);
    destroyAtmosphere();
    destroyFog();
    for (const rhi::PipelineHandle p : pipelines.all()) {
        device->destroyPipeline(p);
    }
}

Result<void> Renderer::Impl::createPipelines(std::string_view shaderDirectory) {
    auto visbuffer = loadSpirv(shaderDirectory, "visbuffer");
    if (!visbuffer) {
        return std::unexpected(visbuffer.error());
    }
    // Task and mesh stages come from single-entry modules: with several task-payload variables
    // in one module, NVIDIA's driver hands the mesh stage an empty payload (#148).
    auto task = loadSpirv(shaderDirectory, "visbuffer_taskMain");
    if (!task) {
        return std::unexpected(task.error());
    }
    auto meshOpaque = loadSpirv(shaderDirectory, "visbuffer_meshMain");
    if (!meshOpaque) {
        return std::unexpected(meshOpaque.error());
    }
    auto meshMasked = loadSpirv(shaderDirectory, "visbuffer_meshMaskedMain");
    if (!meshMasked) {
        return std::unexpected(meshMasked.error());
    }
    constexpr std::array kVisFormats{rhi::Format::Rg32Uint, rhi::Format::Rg32Float,
                                     rhi::Format::R8Unorm};
    // Cull mode is dynamic: each draw sets it from its bucket (docs/rendering.md §8.1).
    const auto createVisBuffer = [&](std::span<const std::uint32_t> meshSpirv,
                                     std::string_view mesh, std::string_view fragment,
                                     std::string_view name) {
        return device->createMeshPipelineAsync(
            rhi::MeshPipelineDesc{.task = {.spirv = *task, .entryPoint = "taskMain"},
                                  .mesh = {.spirv = meshSpirv, .entryPoint = mesh},
                                  .fragment = {.spirv = *visbuffer, .entryPoint = fragment},
                                  .colorFormats = kVisFormats,
                                  .depthFormat = rhi::Format::D32Float,
                                  .dynamicCullMode = true,
                                  .depthTest = true,
                                  .depthWrite = true,
                                  .debugName = name});
    };
    auto opaque = createVisBuffer(*meshOpaque, "meshMain", "fragmentMain", "visbuffer");
    if (!opaque) {
        return std::unexpected(opaque.error());
    }
    pipelines.visbuffer = *opaque;
    auto masked =
        createVisBuffer(*meshMasked, "meshMaskedMain", "fragmentMaskedMain", "visbuffer_masked");
    if (!masked) {
        return std::unexpected(masked.error());
    }
    pipelines.visbufferMasked = *masked;
    auto translucentSpirv = loadSpirv(shaderDirectory, "translucent");
    if (!translucentSpirv) {
        return std::unexpected(translucentSpirv.error());
    }
    // Premultiplied exposed radiance and the reactive mask (docs/rendering.md §9.1); depth is
    // tested against the opaque surfaces, not written.
    constexpr std::array kTranslucentFormats{rhi::Format::Rgba16Float, rhi::Format::R8Unorm};
    constexpr std::array kTranslucentBlend{rhi::ColorBlend::PremultipliedOver,
                                           rhi::ColorBlend::Max};
    auto translucent = device->createMeshPipelineAsync(rhi::MeshPipelineDesc{
        .task = {.spirv = *task, .entryPoint = "taskMain"},
        .mesh = {.spirv = *meshOpaque, .entryPoint = "meshMain"},
        .fragment = {.spirv = *translucentSpirv, .entryPoint = "translucentMain"},
        .colorFormats = kTranslucentFormats,
        .colorBlend = kTranslucentBlend,
        .depthFormat = rhi::Format::D32Float,
        .dynamicCullMode = true,
        .depthTest = true,
        .debugName = "translucent"});
    if (!translucent) {
        return std::unexpected(translucent.error());
    }
    pipelines.translucent = *translucent;
    // The nearest refracting surface's visibility; its depth joins the opaque depth, which the
    // forward pass then tests blended surfaces and particles against.
    constexpr std::array kPrepassFormats{rhi::Format::Rg32Uint, rhi::Format::Rg32Float};
    auto prepass = device->createMeshPipelineAsync(rhi::MeshPipelineDesc{
        .task = {.spirv = *task, .entryPoint = "taskMain"},
        .mesh = {.spirv = *meshOpaque, .entryPoint = "meshMain"},
        .fragment = {.spirv = *visbuffer, .entryPoint = "fragmentTranslucentMain"},
        .colorFormats = kPrepassFormats,
        .depthFormat = rhi::Format::D32Float,
        .dynamicCullMode = true,
        .depthTest = true,
        .depthWrite = true,
        .debugName = "translucent_prepass"});
    if (!prepass) {
        return std::unexpected(prepass.error());
    }
    pipelines.translucentPrepass = *prepass;
    auto particlesSpirv = loadSpirv(shaderDirectory, "particles");
    if (!particlesSpirv) {
        return std::unexpected(particlesSpirv.error());
    }
    auto particles = device->createMeshPipelineAsync(rhi::MeshPipelineDesc{
        .mesh = {.spirv = *particlesSpirv, .entryPoint = "particleMeshMain"},
        .fragment = {.spirv = *particlesSpirv, .entryPoint = "particleFragmentMain"},
        .colorFormats = kTranslucentFormats,
        .colorBlend = kTranslucentBlend,
        .depthFormat = rhi::Format::D32Float,
        .depthTest = true,
        .debugName = "particles"});
    if (!particles) {
        return std::unexpected(particles.error());
    }
    pipelines.particles = *particles;

    struct ComputeEntry {
        std::string_view module;
        std::string_view entry;
        rhi::PipelineHandle* out;
    };
    const std::array entries{
        ComputeEntry{"resolve", "resolveMain", &pipelines.resolve},
        ComputeEntry{"di_presample", "diPresampleMain", &pipelines.diPresample},
        ComputeEntry{"di_candidates_base", "diCandidatesMain", &pipelines.base.diCandidates},
        ComputeEntry{"di_candidates", "diCandidatesMain", &pipelines.extended.diCandidates},
        ComputeEntry{"di_reuse_base", "diReuseMain", &pipelines.base.diReuse},
        ComputeEntry{"di_reuse", "diReuseMain", &pipelines.extended.diReuse},
        ComputeEntry{"cache_base", "cacheUpdateMain", &pipelines.base.cacheUpdate},
        ComputeEntry{"cache", "cacheUpdateMain", &pipelines.extended.cacheUpdate},
        ComputeEntry{"cache", "cacheResolveMain", &pipelines.cacheResolve},
        ComputeEntry{"cache", "cacheUpdateGlassMain", &pipelines.cacheUpdateGlass},
        ComputeEntry{"gi_trace_base", "giTraceMain", &pipelines.base.giTrace},
        ComputeEntry{"gi_trace", "giTraceMain", &pipelines.extended.giTrace},
        ComputeEntry{"gi_trace", "giTraceGlassMain", &pipelines.giTraceGlass},
        ComputeEntry{"gi_reuse_base", "giReuseMain", &pipelines.base.giReuse},
        ComputeEntry{"gi_reuse", "giReuseMain", &pipelines.extended.giReuse},
        ComputeEntry{"gi_trace_base", "giTraceSparseMain", &pipelines.base.giTraceSparse},
        ComputeEntry{"gi_trace", "giTraceSparseMain", &pipelines.extended.giTraceSparse},
        ComputeEntry{"gi_trace", "giTraceSparseGlassMain", &pipelines.giTraceSparseGlass},
        ComputeEntry{"gi_reuse_base", "giReuseSparseMain", &pipelines.base.giReuseSparse},
        ComputeEntry{"gi_reuse", "giReuseSparseMain", &pipelines.extended.giReuseSparse},
        ComputeEntry{"gi_reuse_base", "giUpsampleMain", &pipelines.base.giUpsample},
        ComputeEntry{"gi_reuse", "giUpsampleMain", &pipelines.extended.giUpsample},
        ComputeEntry{"spec_trace_base", "specTraceMain", &pipelines.base.specTrace},
        ComputeEntry{"spec_trace", "specTraceMain", &pipelines.extended.specTrace},
        ComputeEntry{"subsurface", "subsurfaceMain", &pipelines.subsurface},
        ComputeEntry{"denoise", "dnDynamicMain", &pipelines.dnDynamic},
        ComputeEntry{"denoise", "dnTemporalMain", &pipelines.dnTemporal},
        ComputeEntry{"denoise_filter", "dnAtrousMain", &pipelines.dnAtrous},
        ComputeEntry{"denoise_filter", "dnAtrousWideMain", &pipelines.dnAtrousWide},
        ComputeEntry{"denoise_filter", "dnComposeMain", &pipelines.dnCompose},
        ComputeEntry{"denoise_filter", "rrPackMain", &pipelines.rrPack},
        ComputeEntry{"denoise_filter", "rrComposeMain", &pipelines.rrCompose},
        ComputeEntry{"accumulate", "accumulateMain", &pipelines.accumulate},
        ComputeEntry{"translucent", "translucentResolveMain", &pipelines.translucentResolve},
        ComputeEntry{"translucent_denoise", "translucentTemporalMain",
                     &pipelines.translucentTemporal},
        ComputeEntry{"translucent_denoise", "translucentSpatialMain",
                     &pipelines.translucentSpatial},
        ComputeEntry{"translucent_denoise", "translucentGainMain", &pipelines.translucentGain},
        ComputeEntry{"translucent_composite", "compositeMain", &pipelines.translucentComposite},
        ComputeEntry{"spatial", "spatialMain", &pipelines.spatial},
        ComputeEntry{"taau", "taauMain", &pipelines.taau},
        ComputeEntry{"bloom", "bloomDownMain", &pipelines.bloomDown},
        ComputeEntry{"bloom", "bloomUpMain", &pipelines.bloomUp},
        ComputeEntry{"bloom", "bloomCompositeMain", &pipelines.bloomComposite},
        ComputeEntry{"bloom", "flareMain", &pipelines.flare},
        ComputeEntry{"bloom", "glareStreakMain", &pipelines.glareStreak},
        ComputeEntry{"bloom", "glareCompositeMain", &pipelines.glareComposite},
        ComputeEntry{"dof", "dofPrepareMain", &pipelines.dofPrepare},
        ComputeEntry{"dof", "dofTilesMain", &pipelines.dofTiles},
        ComputeEntry{"dof", "dofGatherMain", &pipelines.dofGather},
        ComputeEntry{"dof", "dofCompositeMain", &pipelines.dofComposite},
        ComputeEntry{"motion_blur", "motionPrepareMain", &pipelines.motionPrepare},
        ComputeEntry{"motion_blur", "motionTilesMain", &pipelines.motionTiles},
        ComputeEntry{"motion_blur", "motionBlurMain", &pipelines.motionBlur},
        ComputeEntry{"motion_blur", "motionResolveMain", &pipelines.motionResolve},
        ComputeEntry{"output", "drtMain", &pipelines.drt},
        ComputeEntry{"output", "encodeMain", &pipelines.encode},
        ComputeEntry{"exposure", "histogramMain", &pipelines.exposure},
        ComputeEntry{"pick", "pickMain", &pipelines.pick},
        ComputeEntry{"bsdf_luts", "bsdfLutsMain", &pipelines.bsdfLuts},
        ComputeEntry{"reference_pt", "referenceMain", &pipelines.reference},
        ComputeEntry{"sky", "transmittanceMain", &pipelines.skyTransmittance},
        ComputeEntry{"sky", "multiScatteringMain", &pipelines.skyMultiScattering},
        ComputeEntry{"sky", "skyViewMain", &pipelines.skyView},
        ComputeEntry{"sky", "skyImportanceMain", &pipelines.skyImportance},
        ComputeEntry{"sky", "aerialPerspectiveMain", &pipelines.aerialPerspective},
        ComputeEntry{"instance_cull", "instanceCullMain", &pipelines.instanceCull},
        ComputeEntry{"hiz", "hizTilesMain", &pipelines.hizTiles},
        ComputeEntry{"hiz", "hizTopMain", &pipelines.hizTop},
        ComputeEntry{"froxel_fog", "fogTilesMain", &pipelines.fogTiles},
        ComputeEntry{"froxel_fog", "fogInjectMain", &pipelines.fogInject},
        ComputeEntry{"froxel_fog", "fogIntegrateMain", &pipelines.fogIntegrate},
    };
    for (const ComputeEntry& e : entries) {
        auto spirv = loadSpirv(shaderDirectory, e.module);
        if (!spirv) {
            return std::unexpected(spirv.error());
        }
        auto pipeline = device->createComputePipelineAsync(rhi::ComputePipelineDesc{
            .compute = {.spirv = *spirv, .entryPoint = e.entry}, .debugName = e.entry});
        if (!pipeline) {
            return std::unexpected(pipeline.error());
        }
        *e.out = *pipeline;
    }
    return {};
}

Result<void> Renderer::Impl::waitPipelines() {
    if (pipelinesReady) {
        return {};
    }
    for (const rhi::PipelineHandle p : pipelines.all()) {
        if (auto r = device->waitPipeline(p); !r) {
            return r;
        }
    }
    pipelinesReady = true;
    return {};
}

Result<bool> Renderer::Impl::pollPipelines() {
    if (pipelinesReady) {
        return true;
    }
    bool pending = false;
    for (const rhi::PipelineHandle p : pipelines.all()) {
        switch (device->pipelineStatus(p)) {
        case rhi::PipelineStatus::Pending:
            pending = true;
            break;
        case rhi::PipelineStatus::Ready:
            break;
        case rhi::PipelineStatus::Failed:
            // Finished: returns the build's error without waiting.
            return std::unexpected(device->waitPipeline(p).error());
        }
    }
    pipelinesReady = !pending;
    return pipelinesReady;
}

namespace {

struct LodLevels {
    std::vector<gpu::LodLevel> levels;
    float radius = 0.0F;
};

/// instance_cull's level range (docs/geometry.md §4.1): per non-empty level the error bounds, and
/// a sphere around `center` holding every cluster's own and parent group sphere.
[[nodiscard]] LodLevels lodLevels(const MeshData& data, Vec3 center) {
    LodLevels out;
    const auto reach = [&](gpu::Float3 c, float r) {
        const float dx = c.x - center.x;
        const float dy = c.y - center.y;
        const float dz = c.z - center.z;
        return std::sqrt((dx * dx) + (dy * dy) + (dz * dz)) + r;
    };
    for (std::size_t level = 0; level + 1 < data.levelBegin.size(); ++level) {
        const std::uint32_t first = data.levelBegin[level];
        const std::uint32_t end = data.levelBegin[level + 1];
        if (first == end) {
            continue;
        }
        gpu::LodLevel l{.first = first,
                        .count = end - first,
                        .minError = std::numeric_limits<float>::max(),
                        .maxParentError = 0.0F};
        for (const gpu::ClusterLod& c : data.clusterLods.subspan(first, end - first)) {
            l.minError = std::min(l.minError, c.error);
            l.maxParentError = std::max(l.maxParentError, c.parentError);
            out.radius = std::max(
                {out.radius, reach(c.center, c.radius), reach(c.parentCenter, c.parentRadius)});
        }
        out.levels.push_back(l);
    }
    return out;
}

[[nodiscard]] bool blasLodsValid(const MeshData& data) {
    return data.blasLods.size() < gpu::kBlasLods &&
           std::ranges::all_of(
               data.blasLods,
               [&](const BlasLodData& l) {
                   return !l.indices.empty() && l.indices.size() % 3 == 0 &&
                          std::isfinite(l.error) && l.error >= 0.0F &&
                          std::ranges::all_of(
                              l.indices, [&](std::uint32_t i) { return i < data.vertices.size(); });
               });
}

/// Buffer sections of addMesh; the BLAS LOD1.. index lists come last.
constexpr std::size_t kBlasSection = 7;
using MeshOffsets = std::array<std::uint64_t, kBlasSection + gpu::kBlasLods - 1>;

/// docs/geometry.md §3.2: LOD0 is the full list; coarser LODs never report a smaller error,
/// which the TLAS residency's coarsest-passing search relies on. Entries past the last LOD
/// repeat LOD0 (no instance selects them).
void setBlasLevels(MeshResource& mesh, const MeshData& data, std::uint64_t base,
                   const MeshOffsets& offsets) {
    mesh.blasLodCount = static_cast<std::uint32_t>(data.blasLods.size() + 1);
    float error = 0.0F;
    for (std::uint32_t j = 0; j < gpu::kBlasLods; ++j) {
        const bool own = j > 0 && j < mesh.blasLodCount;
        const std::uint64_t indexOffset = own ? offsets.at(kBlasSection + j - 1) : offsets[1];
        if (own) {
            error = std::max(error, data.blasLods[j - 1].error);
        }
        mesh.record.blasIndices.at(j) = base + indexOffset;
        mesh.record.blasErrors.at(j) = own ? error : 0.0F;
        mesh.blas.at(j) =
            BlasLevel{.triangles =
                          rhi::BlasTriangles{
                              .vertexBuffer = mesh.buffer,
                              .vertexOffset = offsets[0],
                              .vertexCount = static_cast<std::uint32_t>(data.vertices.size()),
                              .vertexStride = sizeof(gpu::MeshVertex),
                              .indexBuffer = mesh.buffer,
                              .indexOffset = indexOffset,
                              .triangleCount = own ? static_cast<std::uint32_t>(
                                                         data.blasLods[j - 1].indices.size() / 3)
                                                   : mesh.triangleCount},
                      .error = mesh.record.blasErrors.at(j)};
    }
}

} // namespace

Result<MeshId> Renderer::Impl::addMesh(const MeshData& data) {
    const std::size_t indexCount = data.indices.size();
    if (indexCount == 0 || indexCount % 3 != 0 || data.vertices.empty()) {
        return makeError(ErrorCode::InvalidArgument,
                         "mesh needs a non-empty triangle list: " + std::string(data.name));
    }
    if (std::ranges::any_of(data.indices,
                            [&](std::uint32_t i) { return i >= data.vertices.size(); })) {
        return makeError(ErrorCode::InvalidArgument,
                         "mesh index out of range: " + std::string(data.name));
    }

    const auto inRange = [](std::uint32_t offset, std::uint32_t count, std::size_t size) {
        return std::size_t{offset} + count <= size;
    };
    const bool meshletsValid =
        !data.meshlets.empty() &&
        std::ranges::all_of(data.meshletVertices,
                            [&](std::uint32_t i) { return i < data.vertices.size(); }) &&
        std::ranges::all_of(data.meshlets, [&](const gpu::Meshlet& m) {
            return m.vertexCount <= gpu::kMeshletMaxVertices &&
                   m.triangleCount <= gpu::kMeshletMaxTriangles &&
                   inRange(m.vertexOffset, m.vertexCount, data.meshletVertices.size()) &&
                   inRange(m.triangleOffset, m.triangleCount, data.meshletTriangles.size());
        });
    if (!meshletsValid) {
        return makeError(ErrorCode::InvalidArgument,
                         "mesh meshlets are missing or out of range: " + std::string(data.name));
    }
    const bool lodValid =
        data.clusterLods.empty()
            ? data.levelBegin.empty()
            : data.clusterLods.size() == data.meshlets.size() && data.levelBegin.size() >= 2 &&
                  data.levelBegin.front() == 0 && data.levelBegin.back() == data.meshlets.size() &&
                  std::ranges::is_sorted(data.levelBegin) && data.levelBegin[1] != 0;
    if (!lodValid) {
        return makeError(ErrorCode::InvalidArgument,
                         "mesh cluster LODs do not match its meshlets: " + std::string(data.name));
    }
    if (!blasLodsValid(data)) {
        return makeError(ErrorCode::InvalidArgument,
                         "mesh BLAS LODs are invalid: " + std::string(data.name));
    }
    // An instance's task items go to one indirect draw (#216).
    if (data.meshlets.size() > std::size_t{rhi::kMaxMeshTaskGroupsX} * gpu::kTaskMeshlets) {
        return makeError(ErrorCode::InvalidArgument,
                         "mesh has too many meshlets for one draw: " + std::string(data.name));
    }

    MeshResource mesh;
    mesh.name = data.name;
    mesh.positions.reserve(data.vertices.size());
    constexpr float kInf = std::numeric_limits<float>::infinity();
    Vec3 lo{.x = kInf, .y = kInf, .z = kInf};
    Vec3 hi{.x = -kInf, .y = -kInf, .z = -kInf};
    for (const gpu::MeshVertex& v : data.vertices) {
        mesh.positions.push_back(Vec3{v.position.x, v.position.y, v.position.z});
        lo = {std::min(lo.x, v.position.x), std::min(lo.y, v.position.y),
              std::min(lo.z, v.position.z)};
        hi = {std::max(hi.x, v.position.x), std::max(hi.y, v.position.y),
              std::max(hi.z, v.position.z)};
    }
    mesh.boundsCenter = {0.5F * (lo.x + hi.x), 0.5F * (lo.y + hi.y), 0.5F * (lo.z + hi.z)};
    // instance_cull's sphere: around the AABB center, through the farthest vertex.
    float radius2 = 0.0F;
    for (const Vec3& p : mesh.positions) {
        const Vec3 d{p.x - mesh.boundsCenter.x, p.y - mesh.boundsCenter.y,
                     p.z - mesh.boundsCenter.z};
        radius2 = std::max(radius2, (d.x * d.x) + (d.y * d.y) + (d.z * d.z));
    }
    mesh.indices.assign(data.indices.begin(), data.indices.end());
    const LodLevels lod = lodLevels(data, mesh.boundsCenter);
    // One buffer: vertices | indices | meshlets | meshlet vertices | meshlet triangles | cluster
    // LODs | LOD levels | BLAS LOD1.. index lists.
    std::array<std::span<const std::byte>, std::tuple_size_v<MeshOffsets>> sections{
        std::as_bytes(data.vertices),         std::as_bytes(data.indices),
        std::as_bytes(data.meshlets),         std::as_bytes(data.meshletVertices),
        std::as_bytes(data.meshletTriangles), std::as_bytes(data.clusterLods),
        std::as_bytes(std::span(lod.levels))};
    for (std::size_t j = 0; j < data.blasLods.size(); ++j) {
        sections.at(kBlasSection + j) = std::as_bytes(data.blasLods[j].indices);
    }
    MeshOffsets offsets{};
    std::uint64_t size = 0;
    for (std::size_t i = 0; i < sections.size(); ++i) {
        offsets[i] = size;
        size = alignUp(size + sections[i].size(), kSectionAlignment);
    }

    auto buffer = device->createBuffer(
        rhi::BufferDesc{.size = size,
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst |
                                 rhi::BufferUsage::AccelerationStructureInput,
                        .category = rhi::MemoryCategory::Geometry,
                        .debugName = mesh.name});
    if (!buffer) {
        return std::unexpected(buffer.error());
    }
    mesh.buffer = *buffer;
    auto staging = createStaging(size, "mesh_staging");
    if (!staging) {
        device->destroyBuffer(mesh.buffer);
        return std::unexpected(staging.error());
    }
    const std::span<std::byte> mapped = device->mappedBytes(*staging);
    for (std::size_t i = 0; i < sections.size(); ++i) {
        // The LOD sections of a mesh without clusters are empty (null data).
        std::ranges::copy(sections[i], mapped.subspan(offsets[i]).begin());
    }

    const std::uint64_t base = device->bufferAddress(mesh.buffer);
    mesh.triangleCount = static_cast<std::uint32_t>(indexCount / 3);
    mesh.meshletCount = static_cast<std::uint32_t>(data.meshlets.size());
    mesh.record = gpu::MeshRecord{
        .vertices = base + offsets[0],
        .meshlets = base + offsets[2],
        .meshletVertices = base + offsets[3],
        .meshletTriangles = base + offsets[4],
        .meshletCount = mesh.meshletCount,
        .triangleCount = mesh.triangleCount,
        .boundsCenter = {mesh.boundsCenter.x, mesh.boundsCenter.y, mesh.boundsCenter.z},
        .boundsRadius = std::sqrt(radius2),
        .clusterLods = data.clusterLods.empty() ? 0 : base + offsets[5],
        .level0Meshlets = data.clusterLods.empty() ? mesh.meshletCount : data.levelBegin[1],
        .lodLevels = lod.levels.empty() ? 0 : base + offsets[6],
        .lodLevelCount = static_cast<std::uint32_t>(lod.levels.size()),
        .lodRadius = lod.radius};
    setBlasLevels(mesh, data, base, offsets);
    if (auto blas = createBlas(mesh, 0); !blas) {
        device->destroyBuffer(*staging);
        device->destroyBuffer(mesh.buffer);
        return std::unexpected(blas.error());
    }
    const rhi::AccelerationStructureHandle blas = mesh.blas[0].handle;
    const rhi::BufferHandle target = mesh.buffer;
    auto id = meshes.emplace(std::move(mesh));
    if (!id) {
        device->destroyAccelerationStructure(blas);
        device->destroyBuffer(*staging);
        device->destroyBuffer(target);
        return std::unexpected(id.error());
    }
    meshOrder.push_back(*id);
    pendingBlas.push_back(BlasRef{.mesh = *id});
    pendingBuffers.push_back(PendingBuffer{.staging = *staging, .target = target, .size = size});
    return *id;
}

Result<ImageId> Renderer::Impl::addImage(const ImageData& image) {
    const auto maxMips =
        static_cast<std::uint32_t>(std::bit_width(std::max(image.width, image.height)));
    const auto given = static_cast<std::uint32_t>(image.mips.size());
    const std::uint32_t levels = image.mipLevels == 0 ? given : image.mipLevels;
    if (image.width == 0 || image.height == 0 || given == 0 || levels > maxMips || given > levels ||
        maxMips > kMaxImageMips) {
        return makeError(ErrorCode::InvalidArgument,
                         "image needs a non-empty extent and mip chain: " +
                             std::string(image.name));
    }
    // docs/geometry.md §6.3: the given levels must include every level of 128 x 128 or smaller.
    const std::uint32_t top = levels - given;
    if (top > 0 && std::max(image.width >> (top - 1), image.height >> (top - 1)) <= 128) {
        return makeError(ErrorCode::InvalidArgument,
                         "a streamed image needs its whole mip tail: " + std::string(image.name));
    }
    const std::uint64_t block = rhi::blockExtent(image.format);
    PendingImage pending;
    std::uint64_t size = 0;
    for (std::uint32_t mip = 0; mip < given; ++mip) {
        const std::uint64_t columns =
            (std::max(image.width >> (top + mip), 1U) + block - 1) / block;
        const std::uint64_t rows = (std::max(image.height >> (top + mip), 1U) + block - 1) / block;
        if (image.mips[mip].size() != columns * rows * rhi::bytesPerTexel(image.format)) {
            return makeError(ErrorCode::InvalidArgument,
                             "image mip size does not match its format: " +
                                 std::string(image.name));
        }
        pending.uploads.push_back(PendingImage::Upload{.offset = size, .mip = mip});
        size = alignUp(size + image.mips[mip].size(), kSectionAlignment);
    }
    ImageResource resource{.top = top,
                           .tail = top,
                           .mipLevels = levels,
                           .width = image.width,
                           .height = image.height,
                           .format = image.format,
                           .name = std::string(image.name)};
    // Streamed images are copied into their replacements (TransferSrc).
    const rhi::TextureUsage usage =
        rhi::TextureUsage::Sampled | rhi::TextureUsage::TransferDst |
        (top > 0 ? rhi::TextureUsage::TransferSrc : rhi::TextureUsage::None);
    const auto descAt = [&](std::uint32_t level) {
        return rhi::TextureDesc{.width = std::max(image.width >> level, 1U),
                                .height = std::max(image.height >> level, 1U),
                                .mipLevels = levels - level,
                                .format = image.format,
                                .usage = usage,
                                .category = rhi::MemoryCategory::Textures,
                                .debugName = resource.name};
    };
    if (resource.streamed()) {
        for (std::uint32_t level = 0; level <= top; ++level) {
            auto requirements = device->memoryRequirements(descAt(level));
            if (!requirements) {
                return std::unexpected(requirements.error());
            }
            resource.bytesAtTop.at(level) = requirements->size;
        }
    }
    auto texture = device->createTexture(descAt(top));
    if (!texture) {
        return std::unexpected(texture.error());
    }
    auto staging = createStaging(size, "image_staging");
    if (!staging) {
        device->destroyTexture(*texture);
        return std::unexpected(staging.error());
    }
    const std::span<std::byte> mapped = device->mappedBytes(*staging);
    for (PendingImage::Upload& upload : pending.uploads) {
        const std::vector<std::byte>& bytes = image.mips[upload.mip];
        std::memcpy(mapped.subspan(upload.offset).data(), bytes.data(), bytes.size());
        upload.staging = *staging;
    }
    resource.texture = *texture;
    resource.sampled = device->sampledIndex(*texture);
    resource.uploadPending = true;
    auto id = images.emplace(std::move(resource));
    if (!id) {
        device->destroyBuffer(*staging);
        device->destroyTexture(*texture);
        return std::unexpected(id.error());
    }
    const ImageResource& added = *images.get(*id);
    if (added.streamed()) {
        ++streaming.streamedImages;
        ownSlot(*id, added);
    }
    pending.image = *id;
    pending.stagings.push_back(*staging);
    pending.target = *texture;
    pendingImages.push_back(std::move(pending));
    return *id;
}

Result<void> Renderer::Impl::ensureHistory(platform::Extent extent, bool withDenoiser) {
    if (historyExtent.width != extent.width || historyExtent.height != extent.height) {
        if (auto r = createReservoirHistory(extent); !r) {
            return r;
        }
    }
    // A mode switch releases the other mode's set before the new one is allocated, so it needs
    // one mode's targets, as a resize does (#119). Neither set carries over a switch: Mean
    // restarts its average and the denoiser resets after a non-Temporal frame.
    if (withDenoiser) {
        if (auto drained = drainRetired(*device, retireHistoryTextures(*device, history));
            !drained) {
            return drained;
        }
        return ensureDenoiser(extent);
    }
    bool retired = false;
    for (auto& set : denoiser) {
        retired = retireHistoryTextures(*device, set) || retired;
    }
    denoiserExtent = {};
    if (auto drained = drainRetired(*device, retired); !drained) {
        return drained;
    }
    if (history[0].texture.isValid()) {
        return {};
    }
    // The Mean and Converge accumulation history exists only once such a frame is rendered.
    auto next = allocateHistoryTextures<2>(*device, [&](std::size_t) {
        return rhi::TextureDesc{.width = extent.width,
                                .height = extent.height,
                                .format = rhi::Format::Rgba32Float,
                                // TransferSrc: Readback::Accumulated.
                                .usage =
                                    rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc,
                                .category = rhi::MemoryCategory::TransientTargets,
                                .debugName = "history"};
    });
    if (!next) {
        return std::unexpected(next.error());
    }
    history = *next;
    return {};
}

Result<void> Renderer::Impl::createReservoirHistory(platform::Extent extent) {
    // The accumulation history shares the extent: it is recreated by the next Mean or Converge
    // frame. A failure leaves historyExtent empty, so the retry allocates again.
    diHistoryValid = false;
    historyExtent = {};
    const bool retiredTextures = retireHistoryTextures(*device, history);
    const bool retiredBuffers = retireReservoirs(*device, diHistory, giHistory);
    if (auto drained = drainRetired(*device, retiredTextures || retiredBuffers); !drained) {
        return drained;
    }
    decltype(diHistory) nextDi{};
    decltype(giHistory) nextGi{};
    const std::uint64_t pixels = std::uint64_t{extent.width} * extent.height;
    const auto create = [&](std::uint64_t bytes, std::string_view name) {
        return device->createBuffer(
            rhi::BufferDesc{.size = pixels * bytes,
                            .usage = rhi::BufferUsage::Storage,
                            .category = rhi::MemoryCategory::TransientTargets,
                            .debugName = name});
    };
    for (std::size_t i = 0; i < nextDi.size(); ++i) {
        auto di = create(sizeof(gpu::DiHistory), "di_history");
        auto gi = create(sizeof(gpu::GiReservoir), "gi_history");
        nextDi.at(i).buffer = di.value_or(rhi::BufferHandle{});
        nextGi.at(i).buffer = gi.value_or(rhi::BufferHandle{});
        if (!di || !gi) {
            retireReservoirs(*device, nextDi, nextGi);
            return std::unexpected(!di ? di.error() : gi.error());
        }
    }
    diHistory = nextDi;
    giHistory = nextGi;
    historyExtent = extent;
    return {};
}

} // namespace kagami::renderer

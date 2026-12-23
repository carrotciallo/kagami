// SPDX-License-Identifier: Apache-2.0
// Geometry page streaming in the renderer (docs/geometry.md §4.3 streaming clamp, §6.2, Phase 7b
// B5): a mesh added with its coarse page alone draws a closed coarser cut over BLAS LOD2, asks for
// its fine page while an instance needs it, and once the test loads the page renders exactly what
// the whole mesh renders. The Geometry budget keeps the page of the nearer mesh, a page nobody
// needed for the hold is dropped with its BLAS LODs, and a read can outlive its mesh. The
// AccelerationStructures budget keeps the finest BLAS LOD of the nearer mesh (§5.2, B6).

#include "cook_mesh.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kExtent{.width = 128, .height = 128};
/// Thresholds far below a pixel: at 128 pixels the coarse page alone would meet the defaults.
constexpr float kLodPixels = 1.0F / 32.0F;
constexpr float kRtLodPixels = 0.02F;

/// A cooked unit sphere, read back from its .kmesh bytes, and the fine page those bytes hold.
struct CookedSphere {
    runtime::CookedMesh mesh;
    std::vector<std::byte> page;
};

[[nodiscard]] CookedSphere cookSphere() {
    const MeshBuffers sphere = makeSphere(128, 256);
    const std::vector<std::byte> file = runtime::writeCookedMesh(value(
        cooker::cookMesh(sphere.vertices, sphere.indices, cooker::MeshPages::Split), "cookMesh"));
    runtime::CookedMesh mesh = value(runtime::readCookedMesh(file), "readCookedMesh");
    REQUIRE(mesh.streamable());
    const auto page = std::span(file).subspan(mesh.finePageOffset);
    return {.mesh = std::move(mesh), .page = {page.begin(), page.end()}};
}

/// Adds the sphere whole, or with its coarse page alone.
[[nodiscard]] renderer::MeshId addSphere(const RendererFixture& f, const CookedSphere& sphere,
                                         bool streamed) {
    const runtime::CookedMesh& m = sphere.mesh;
    const std::vector<gpu::ClusterLod> lods = runtime::clusterLods(m);
    std::vector<renderer::BlasLodData> blasLods = runtime::blasLods(m);
    renderer::MeshData data{.vertices = m.vertices,
                            .indices = m.indices,
                            .meshlets = m.meshlets.meshlets,
                            .meshletVertices = m.meshlets.vertices,
                            .meshletTriangles = m.meshlets.triangles,
                            .clusterLods = lods,
                            .levelBegin = m.levelBegin,
                            .blasLods = blasLods,
                            .name = "cooked_sphere",
                            .finePage = std::nullopt};
    if (streamed) {
        const auto count = [](const auto& all, std::uint32_t coarse) {
            return static_cast<std::uint32_t>(all.size()) - coarse;
        };
        data.finePage = renderer::FinePage{
            .vertices = count(m.vertices, m.coarseVertexCount),
            .meshletVertices = count(m.meshlets.vertices, m.coarseMeshletVertexCount),
            .meshletTriangles = count(m.meshlets.triangles, m.coarseMeshletTriangleCount),
            .indices = count(m.indices, 0),
            .blasLod1Indices = count(blasLods.front().indices, 0),
            .boundsMin = m.boundsMin,
            .boundsMax = m.boundsMax};
        data.vertices = data.vertices.first(m.coarseVertexCount);
        data.indices = {};
        data.meshletVertices = data.meshletVertices.first(m.coarseMeshletVertexCount);
        data.meshletTriangles = data.meshletTriangles.first(m.coarseMeshletTriangleCount);
        blasLods.front().indices = {};
    }
    return value(f.renderer->addMesh(data), "addMesh");
}

[[nodiscard]] renderer::MaterialId addGrey(const RendererFixture& f) {
    return f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
}

[[nodiscard]] renderer::InstanceDesc instanceAt(renderer::MeshId mesh, renderer::MaterialId grey,
                                                Vec3d position, std::uint32_t entity = 0) {
    const renderer::Placement at = placeAt(position);
    return {.mesh = mesh, .material = grey, .entity = entity, .current = at, .previous = at};
}

/// Sunlit from behind the camera, which sits at `z` and looks along -Z.
[[nodiscard]] renderer::FrameDesc frameOf(std::span<const renderer::InstanceDesc> instances,
                                          double z) {
    static const std::array kLights{
        renderer::LightDesc{.type = renderer::LightType::Directional, .intensity = 10.0F}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, z});
    return {.camera = camera,
            .previousCamera = camera,
            .instances = instances,
            .lights = kLights,
            .indirectLighting = false,
            .lodPixels = kLodPixels,
            .rtLodPixels = kRtLodPixels};
}

/// Loads every requested page into staging and commits it. Returns the meshes served.
std::vector<renderer::MeshId> serve(const RendererFixture& f, const CookedSphere& sphere) {
    std::vector<renderer::MeshId> served;
    const std::vector<renderer::ResidencyRequest> requests(f.renderer->residencyRequests().begin(),
                                                           f.renderer->residencyRequests().end());
    for (const renderer::ResidencyRequest& request : requests) {
        const auto& page = std::get<renderer::MeshPage>(request);
        REQUIRE(page.bytes == sphere.page.size());
        const std::span<std::byte> staging = value(f.renderer->stagingFor(request), "stagingFor");
        std::ranges::copy(sphere.page, staging.begin());
        f.renderer->commitResidency(request, true);
        served.push_back(page.mesh);
    }
    return served;
}

[[nodiscard]] std::uint64_t usedBytes(const rhi::Device& device, rhi::MemoryCategory category) {
    return device.memoryStats().categories.at(static_cast<std::size_t>(category)).used;
}

struct Coverage {
    std::uint32_t inside = 0;   ///< Pixels of the reference silhouette eroded by 1 px.
    std::uint32_t cracks = 0;   ///< Of those, empty in the other image.
    std::uint32_t shadowed = 0; ///< Of those, less than half as bright.
};

[[nodiscard]] Coverage compare(const renderer::FrameReadback& reference,
                               const renderer::FrameReadback& other) {
    const auto covered = [](const renderer::FrameReadback& r, std::size_t x, std::size_t y) {
        return r.visibility[((y * r.width) + x) * 2] != gpu::kInvalidInstance;
    };
    const auto green = [](const renderer::FrameReadback& r, std::size_t x, std::size_t y) {
        return r.radiance[(((y * r.width) + x) * 4) + 1];
    };
    Coverage out;
    for (std::size_t y = 1; y + 1 < kExtent.height; ++y) {
        for (std::size_t x = 1; x + 1 < kExtent.width; ++x) {
            if (!covered(reference, x, y) || !covered(reference, x - 1, y) ||
                !covered(reference, x + 1, y) || !covered(reference, x, y - 1) ||
                !covered(reference, x, y + 1)) {
                continue;
            }
            ++out.inside;
            if (!covered(other, x, y)) {
                ++out.cracks;
            } else if (green(other, x, y) < 0.5F * green(reference, x, y)) {
                ++out.shadowed;
            }
        }
    }
    return out;
}

} // namespace

TEST_CASE("B5: a mesh without its fine page draws closed, then loads it and matches the whole" *
          doctest::test_suite("gpu-streaming")) {
    const CookedSphere sphere = cookSphere();
    const renderer::FrameTarget target{.extent = kExtent,
                                       .readbacks = Readback::Visibility | Readback::Radiance};
    constexpr std::uint32_t kFrames = 16;
    constexpr double kDistance = 2.5;
    renderer::FrameReadback whole;
    std::uint32_t wholeMeshlets = 0;
    {
        const RendererFixture f;
        const std::array instances{instanceAt(addSphere(f, sphere, false), addGrey(f), {})};
        whole = f.render(frameOf(instances, kDistance), target, kFrames);
        wholeMeshlets = f.renderer->stats().drawnMeshlets;
    }
    const RendererFixture f;
    const std::array instances{instanceAt(addSphere(f, sphere, true), addGrey(f), {})};
    renderer::FrameDesc frame = frameOf(instances, kDistance);
    for (const float lodPixels : {kLodPixels, 0.0F}) { // the LOD test, then the level-0 path
        CAPTURE(lodPixels);
        frame.lodPixels = lodPixels;
        const auto coarse = f.render(frame, target, kFrames);
        const renderer::GpuStats stats = f.renderer->stats();
        const Coverage coverage = compare(whole, coarse);
        CHECK(coverage.inside > 1000);
        CHECK(coverage.cracks == 0);
        CHECK(coverage.shadowed == 0);
        CHECK(stats.drawnMeshlets > 0);
        CHECK(stats.drawnMeshlets < wholeMeshlets);
        CHECK(stats.blasLods == std::vector<std::uint8_t>{2});
        CHECK(stats.geometry.missing == 1);
        CHECK(f.renderer->residencyRequests().size() == 1);
    }
    CHECK(serve(f, sphere).size() == 1);
    frame.lodPixels = kLodPixels;
    const auto full = f.render(frame, target, kFrames);
    const renderer::GpuStats stats = f.renderer->stats();
    CHECK(stats.geometry.missing == 0);
    CHECK(stats.geometry.failedAllocations == 0);
    CHECK(stats.geometry.residentBytes == stats.geometry.wantedBytes);
    CHECK(stats.drawnMeshlets == wholeMeshlets);
    CHECK(f.renderer->residencyRequests().empty());
    CHECK(full.visibility == whole.visibility);
    CHECK(full.radiance == whole.radiance);
}

TEST_CASE("B5: the Geometry budget keeps the fine page of the nearer mesh" *
          doctest::test_suite("gpu-streaming")) {
    const CookedSphere sphere = cookSphere();
    // After the headroom (1/8), two coarse pages and one and a half fine ones: one fine page fits.
    // The records before the pages stand in for the buffers' cluster tables.
    const std::uint64_t coarse = sphere.mesh.finePageOffset;
    const std::uint64_t budget = ((2 * coarse) + (3 * sphere.page.size() / 2)) * 8 / 7;
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(static_cast<std::size_t>(rhi::MemoryCategory::Geometry)) = budget;
    const RendererFixture f({.memoryBudgets = budgets});
    const renderer::MaterialId grey = addGrey(f);
    const std::array meshes{addSphere(f, sphere, true), addSphere(f, sphere, true)};
    std::uint32_t evicted = 0;
    std::uint32_t frameIndex = 0;
    const auto run = [&](std::size_t nearer) {
        const std::array instances{instanceAt(meshes.at(nearer), grey, {-1.1, 0.0, 0.0}, 1),
                                   instanceAt(meshes.at(1 - nearer), grey, {1.1, 0.0, -2.0}, 2)};
        std::vector<renderer::MeshId> served;
        for (std::uint32_t i = 0; i < 16; ++i) {
            unwrap(f.device->beginFrame(), "beginFrame");
            renderer::FrameDesc frame = frameOf(instances, 3.0);
            frame.frameIndex = frameIndex++;
            frame.resetHistory = i == 0;
            unwrap(f.renderer->renderFrame(frame, {.extent = kExtent}), "renderFrame");
            const std::vector<renderer::MeshId> now = serve(f, sphere);
            served.insert(served.end(), now.begin(), now.end());
            const renderer::GpuStats stats = f.renderer->stats();
            evicted += stats.geometry.evicted;
            CHECK(usedBytes(*f.device, rhi::MemoryCategory::Geometry) <= budget);
            CHECK(stats.geometry.failedAllocations == 0);
        }
        const renderer::GpuStats stats = f.renderer->stats();
        CHECK(stats.geometry.missing == 1);
        CHECK(stats.blasLods.at(0) < 2);
        CHECK(stats.blasLods.at(1) >= 2);
        return served;
    };
    CHECK(run(0) == std::vector{meshes[0]});
    CHECK(evicted == 0);
    CHECK(run(1) == std::vector{meshes[1]});
    CHECK(evicted == 1);
}

TEST_CASE("B6: the AccelerationStructures budget keeps BLAS LOD0 of the nearer mesh" *
          doctest::test_suite("gpu-streaming")) {
    const CookedSphere sphere = cookSphere();
    constexpr auto kCategory = rhi::MemoryCategory::AccelerationStructures;
    struct Run {
        std::uint32_t evicted = 0;
        /// What a LOD0 not built yet asks for, which is its size before compaction.
        std::uint64_t builtBytes = 0;
    };
    // Two spheres that both want LOD0 in the TLAS, rendered until builds and compactions settle.
    const auto run = [&](const RendererFixture& f, const std::array<renderer::MeshId, 2>& meshes,
                         renderer::MaterialId grey, std::size_t nearer, std::uint64_t budget) {
        const std::array instances{instanceAt(meshes.at(nearer), grey, {-1.1, 0.0, 0.0}, 1),
                                   instanceAt(meshes.at(1 - nearer), grey, {1.1, 0.0, -2.0}, 2)};
        renderer::FrameDesc frame = frameOf(instances, 3.0);
        frame.rtLodPixels = 0.0F;
        Run result;
        for (std::uint32_t i = 0; i < 40; ++i) {
            unwrap(f.device->beginFrame(), "beginFrame");
            frame.frameIndex = i;
            frame.resetHistory = i == 0;
            unwrap(f.renderer->renderFrame(frame, {.extent = kExtent}), "renderFrame");
            (void)serve(f, sphere);
            const renderer::GpuStats::Residency stats = f.renderer->stats().accelerationStructures;
            result.evicted += stats.evicted;
            if (result.builtBytes == 0 && stats.missing > 0) {
                result.builtBytes = (stats.wantedBytes - stats.residentBytes) / stats.missing;
            }
            CHECK(usedBytes(*f.device, kCategory) <= budget);
        }
        return result;
    };
    auto budgets = rhi::kDefaultMemoryBudgets;
    std::uint64_t& budget = budgets.at(static_cast<std::size_t>(kCategory));
    {
        const RendererFixture f({.memoryBudgets = budgets});
        const std::array meshes{addSphere(f, sphere, true), addSphere(f, sphere, true)};
        const Run whole = run(f, meshes, addGrey(f), 0, budget);
        CHECK(whole.evicted == 0);
        const renderer::GpuStats stats = f.renderer->stats();
        CHECK(stats.accelerationStructures.missing == 0);
        REQUIRE(stats.blasLods == std::vector<std::uint8_t>{0, 0});
        // Both LOD0 are resident. After the headroom (1/8), leave room for one compacted LOD0 and
        // most of one as built, so that neither mesh can keep or refine to LOD0 beside the other.
        // Drivers differ in how much compaction saves, and the build needs its full size.
        const std::uint64_t lod0 = stats.accelerationStructures.residentBytes / 2;
        REQUIRE(whole.builtBytes >= lod0);
        budget = (usedBytes(*f.device, kCategory) - lod0 + whole.builtBytes - (lod0 / 16)) * 8 / 7;
        MESSAGE("LOD0 takes " << whole.builtBytes << " bytes as built, " << lod0 << " compacted");
    }
    const RendererFixture f({.memoryBudgets = budgets});
    const renderer::MaterialId grey = addGrey(f);
    const std::array meshes{addSphere(f, sphere, true), addSphere(f, sphere, true)};
    for (const std::size_t nearer : {std::size_t{0}, std::size_t{1}}) {
        CAPTURE(nearer);
        const std::uint32_t evicted = run(f, meshes, grey, nearer, budget).evicted;
        CHECK((evicted > 0) == (nearer == 1));
        const renderer::GpuStats stats = f.renderer->stats();
        CHECK(stats.accelerationStructures.missing == 1);
        CHECK(stats.blasLods == std::vector<std::uint8_t>{0, 1});
    }
}

TEST_CASE("B5: a fine page nobody needs is dropped after the hold" *
          doctest::test_suite("gpu-streaming")) {
    const CookedSphere sphere = cookSphere();
    const RendererFixture f;
    const std::array instances{instanceAt(addSphere(f, sphere, true), addGrey(f), {})};
    const auto step = [&](double z, std::uint32_t index) {
        unwrap(f.device->beginFrame(), "beginFrame");
        renderer::FrameDesc frame = frameOf(instances, z);
        frame.frameIndex = index;
        frame.resetHistory = index == 0;
        unwrap(f.renderer->renderFrame(frame, {.extent = kExtent}), "renderFrame");
        return f.renderer->stats();
    };
    for (std::uint32_t i = 0; i < 8; ++i) {
        (void)step(2.5, i);
        (void)serve(f, sphere);
    }
    REQUIRE(f.renderer->stats().geometry.missing == 0);
    REQUIRE(f.renderer->stats().blasLods == std::vector<std::uint8_t>{0});
    std::uint32_t evicted = 0;
    // 100 m away the coarse page meets both thresholds. The BLAS LOD coarsens after its own 30
    // frames, and only then does the page's 120-frame hold start.
    for (std::uint32_t i = 0; i < 170; ++i) {
        const renderer::GpuStats stats = step(100.0, 8 + i);
        evicted += stats.geometry.evicted;
        CHECK(f.renderer->residencyRequests().empty());
        if (i < 100) {
            CHECK(evicted == 0);
        }
    }
    CHECK(evicted == 1);
    const renderer::GpuStats stats = f.renderer->stats();
    CHECK(stats.geometry.residentBytes == stats.geometry.wantedBytes);
    CHECK(stats.blasLods.at(0) >= 2);
}

TEST_CASE("B5: a page read in flight outlives the mesh it was for" *
          doctest::test_suite("gpu-streaming")) {
    const CookedSphere sphere = cookSphere();
    const RendererFixture f;
    const renderer::MeshId mesh = addSphere(f, sphere, true);
    const renderer::MaterialId grey = addGrey(f);
    const std::array instances{instanceAt(mesh, grey, {})};
    const auto step = [&](const renderer::FrameDesc& frame) {
        unwrap(f.device->beginFrame(), "beginFrame");
        unwrap(f.renderer->renderFrame(frame, {.extent = kExtent}), "renderFrame");
    };
    // The first frame notes the need, the second lists the request.
    step(frameOf(instances, 2.5));
    step(frameOf(instances, 2.5));
    REQUIRE(f.renderer->residencyRequests().size() == 1);
    const renderer::ResidencyRequest request = f.renderer->residencyRequests().front();
    const std::span<std::byte> staging = value(f.renderer->stagingFor(request), "stagingFor");
    unwrap(f.renderer->removeMesh(mesh), "removeMesh");
    std::ranges::fill(staging, std::byte{0x7F});
    f.renderer->commitResidency(request, true);
    const std::array other{instanceAt(f.addMesh(makeQuad()), grey, {})};
    step(frameOf(other, 2.5));
    CHECK(f.renderer->residencyRequests().empty());
    CHECK(f.renderer->stats().geometry.residentBytes == 0);
}

TEST_CASE("B5: an emissive instance rejects a mesh with a streamed page" *
          doctest::test_suite("gpu-streaming")) {
    const CookedSphere sphere = cookSphere();
    const RendererFixture f;
    const std::array instances{instanceAt(addSphere(f, sphere, true),
                                          f.addMaterial({.emissive = {1.0F, 1.0F, 1.0F}}), {})};
    unwrap(f.device->beginFrame(), "beginFrame");
    const auto rendered = f.renderer->renderFrame(frameOf(instances, 2.5), {.extent = kExtent});
    REQUIRE_FALSE(rendered);
    CHECK((rendered.error().code == ErrorCode::InvalidArgument));
}

} // namespace kagami::test

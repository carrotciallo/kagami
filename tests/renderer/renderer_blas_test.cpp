// SPDX-License-Identifier: Apache-2.0
// 7b B4: BLAS compaction (docs/geometry.md §5.2) and TLAS residency (§5.1). Every BLAS is built
// with AllowCompaction and replaced by its compacted copy once the size query reads back:
// acceleration-structure memory drops and a ray-traced shadow renders the same before and after
// the swap. Each instance traces the coarsest BLAS LOD its distance allows, with pinned instances
// at LOD0, tiny ones out of the TLAS, and hysteresis on coarsening.

#include "cook_mesh.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kExtent{.width = 64, .height = 64};
constexpr double kFov = 1.0; // cameraAt's vertical field of view

/// A cooked unit sphere (radius 1 m) with its cluster and BLAS LODs.
struct CookedSphere {
    renderer::MeshId mesh;
    std::vector<float> blasErrors; ///< LOD1..
};

[[nodiscard]] CookedSphere addCookedSphere(const RendererFixture& f) {
    const MeshBuffers sphere = makeSphere(64, 128);
    const runtime::CookedMesh cooked = value(
        cooker::cookMesh(sphere.vertices, sphere.indices, cooker::MeshPages::Split), "cookMesh");
    const std::vector<gpu::ClusterLod> lods = runtime::clusterLods(cooked);
    const std::vector<renderer::BlasLodData> blasLods = runtime::blasLods(cooked);
    CookedSphere out{.mesh =
                         value(f.renderer->addMesh({.vertices = cooked.vertices,
                                                    .indices = cooked.indices,
                                                    .meshlets = cooked.meshlets.meshlets,
                                                    .meshletVertices = cooked.meshlets.vertices,
                                                    .meshletTriangles = cooked.meshlets.triangles,
                                                    .clusterLods = lods,
                                                    .levelBegin = cooked.levelBegin,
                                                    .blasLods = blasLods,
                                                    .name = "cooked_sphere"}),
                               "addMesh")};
    for (const renderer::BlasLodData& lod : blasLods) {
        out.blasErrors.push_back(lod.error);
    }
    return out;
}

/// Distance from the camera to the sphere's center at which BLAS LOD error `error` projects to
/// `pixels / tau_rt` of the threshold (docs/geometry.md §5.1), for a sphere of radius `radius`.
[[nodiscard]] double switchDistance(float error, double radius, double pixels) {
    const double lodScale = kExtent.height / (2.0 * std::tan(0.5 * kFov) * 2.0); // tau_rt = 2 px
    return radius + (pixels * error * lodScale);
}

[[nodiscard]] std::uint64_t asUsed(const rhi::Device& device) {
    return device.memoryStats()
        .categories.at(static_cast<std::size_t>(rhi::MemoryCategory::AccelerationStructures))
        .used;
}

[[nodiscard]] float luminanceAt(const renderer::FrameReadback& r, std::uint32_t x,
                                std::uint32_t y) {
    const std::size_t i = ((std::size_t{y} * r.width) + x) * 4;
    return (0.2627F * r.radiance[i]) + (0.678F * r.radiance[i + 1]) + (0.0593F * r.radiance[i + 2]);
}

TEST_CASE("B4: compacted BLAS free memory and trace the same shadow") {
    const RendererFixture f;
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement ground = placeAt({}, {10.0F, 10.0F, 1.0F});
    // A 0.5 m sphere floating 0.25 m above the plane; the sun 45 degrees off the normal casts its
    // shadow over plane x in about [-0.85, -0.15].
    const renderer::Placement ball = placeAt({0.0, 0.0, 0.5}, {0.5F, 0.5F, 0.5F});
    const std::array instances{
        renderer::InstanceDesc{
            .mesh = f.addMesh(makeQuad()), .material = gray, .current = ground, .previous = ground},
        renderer::InstanceDesc{.mesh = f.addMesh(makeSphere(32, 64)),
                               .material = gray,
                               .current = ball,
                               .previous = ball},
    };
    const float half = std::numbers::pi_v<float> / 8.0F; // Half of a 45-degree turn about +Y.
    const std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional,
                            .placement = placeAt({}, {1.0F, 1.0F, 1.0F},
                                                 Quat{.y = std::sin(half), .w = std::cos(half)}),
                            .intensity = 10.0F}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .lights = lights,
                                    .accumulation = renderer::Accumulation::Converge};
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Radiance};

    // Frame 0 builds both BLAS; the size queries read back kFramesInFlight frames later.
    const auto before = f.render(frame, target, 1);
    unwrap(f.device->waitIdle(), "finish the build frame");
    const std::uint64_t built = asUsed(*f.device);
    const auto after = f.render(frame, target, rhi::kFramesInFlight + 2);
    unwrap(f.device->waitIdle(), "finish the compaction frames");
    const std::uint64_t compacted = asUsed(*f.device);
    MESSAGE("AS memory: ", built, " -> ", compacted, " bytes");
    CHECK(compacted < built);

    // Plane x = -0.6 m (column 20) is in the shadow, x = +0.9 m (column 50) is sunlit.
    constexpr std::uint32_t kRow = 32;
    for (const auto* r : {&before, &after}) {
        CHECK(luminanceAt(*r, 20, kRow) < 0.2F * luminanceAt(*r, 50, kRow));
    }
    CHECK(luminanceAt(after, 50, kRow) ==
          doctest::Approx(luminanceAt(before, 50, kRow)).epsilon(0.05));
}

TEST_CASE("B4: TLAS residency picks BLAS LODs by distance, pins and drops") {
    const RendererFixture f;
    const CookedSphere sphere = addCookedSphere(f);
    REQUIRE(sphere.blasErrors.size() == 3);
    const renderer::MaterialId gray = f.addMaterial({.metallic = 0.0F});
    const renderer::MaterialId glowing = f.addMaterial({.emissive = {1.0F, 1.0F, 1.0F}});
    // Half the distance where LOD3 passes: some finer LOD; 200 m: LOD3.
    const double near = switchDistance(sphere.blasErrors[2], 1.0, 0.5);
    const auto instance = [&](double z, float scale, renderer::MaterialId material) {
        const renderer::Placement at = placeAt({0.0, 0.0, -z}, {scale, scale, scale});
        return renderer::InstanceDesc{
            .mesh = sphere.mesh, .material = material, .current = at, .previous = at};
    };
    const std::array instances{
        instance(near, 1.0F, gray),     instance(200.0, 1.0F, gray),
        instance(200.0, 1.0F, glowing), // an emitter: pinned
        instance(200.0, 0.01F, gray),   // 1 cm radius at 200 m: below 1/2048 rad
        instance(400.0, 20.0F, gray),   // 20 m radius: pinned
    };
    const renderer::CameraDesc camera = cameraAt({});
    renderer::FrameDesc frame{.camera = camera, .previousCamera = camera, .instances = instances};
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Depth};
    (void)f.render(frame, target, 2);
    const std::vector<std::uint8_t> lods = f.renderer->stats().blasLods;
    REQUIRE(lods.size() == instances.size());
    CAPTURE(near);
    CHECK(lods[0] < 3);
    CHECK(lods[1] == 3);
    CHECK(lods[2] == 0);
    CHECK(lods[3] == renderer::kNotInTlas);
    CHECK(lods[4] == 0);

    frame.rtLodPixels = 0.0F; // residency off: LOD0 everywhere
    (void)f.render(frame, target, 2);
    CHECK(f.renderer->stats().blasLods == std::vector<std::uint8_t>(instances.size(), 0));
}

TEST_CASE("B4: TLAS residency refines at once and coarsens after its hold") {
    const RendererFixture f;
    const CookedSphere sphere = addCookedSphere(f);
    REQUIRE(sphere.blasErrors.size() == 3);
    const renderer::MaterialId gray = f.addMaterial({.metallic = 0.0F});
    std::array<renderer::InstanceDesc, 1> instances{};
    const renderer::CameraDesc camera = cameraAt({});
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Depth};
    const auto lodAt = [&](double pixels) {
        const double z = switchDistance(sphere.blasErrors[2], 1.0, pixels);
        const renderer::Placement at = placeAt({0.0, 0.0, -z});
        instances[0] = {.mesh = sphere.mesh, .material = gray, .current = at, .previous = at};
        (void)f.render({.camera = camera, .previousCamera = camera, .instances = instances},
                       target);
        return f.renderer->stats().blasLods.at(0);
    };
    CHECK(lodAt(1.3) == 3); // a new instance takes its tier at once
    CHECK(lodAt(0.9) < 3);  // refining never waits
    // Coarsening past the 1.15x margin waits 30 frames.
    std::uint32_t frames = 1;
    while (lodAt(1.3) < 3) {
        ++frames;
        REQUIRE(frames <= 40);
    }
    CHECK(frames == 30);
    // Inside the margin it never coarsens.
    CHECK(lodAt(0.9) < 3);
    for (std::uint32_t i = 0; i < 40; ++i) {
        CHECK(lodAt(1.1) < 3);
    }
}

} // namespace
} // namespace kagami::test

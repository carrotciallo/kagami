// SPDX-License-Identifier: Apache-2.0
// 7b B3: cluster LOD selection (docs/geometry.md §4.3) and the raster/RT offset (§4.4). A cooked
// sphere at 1 px against level 0: fewer meshlets, no cracks in its silhouette, and no self-shadow
// on its sunlit side, where the coarse raster surface meets the LOD0 BLAS. Gate G-selfhit (§9)
// repeats the self-shadow check on a Stress-7b rock at 8 px against the direct-light shadow mask,
// over the LOD0 BLAS and over BLAS LOD3 (B4).

#include "cook_mesh.hpp"
#include "renderer_fixtures.hpp"
#include "terrain_mesh.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <utility>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kExtent{.width = 128, .height = 128};

[[nodiscard]] renderer::MeshId addCookedMesh(const RendererFixture& f, const MeshBuffers& mesh) {
    const runtime::CookedMesh cooked =
        value(cooker::cookMesh(mesh.vertices, mesh.indices, cooker::MeshPages::Split), "cookMesh");
    const std::vector<gpu::ClusterLod> lods = runtime::clusterLods(cooked);
    const std::vector<renderer::BlasLodData> blasLods = runtime::blasLods(cooked);
    return value(f.renderer->addMesh({.vertices = cooked.vertices,
                                      .indices = cooked.indices,
                                      .meshlets = cooked.meshlets.meshlets,
                                      .meshletVertices = cooked.meshlets.vertices,
                                      .meshletTriangles = cooked.meshlets.triangles,
                                      .clusterLods = lods,
                                      .levelBegin = cooked.levelBegin,
                                      .blasLods = blasLods,
                                      .name = "cooked_sphere"}),
                 "addMesh");
}

[[nodiscard]] bool covered(const renderer::FrameReadback& r, std::size_t x, std::size_t y) {
    return r.visibility[((y * r.width) + x) * 2] != gpu::kInvalidInstance;
}

[[nodiscard]] float luminance(const renderer::FrameReadback& r, std::size_t x, std::size_t y) {
    const std::size_t i = ((y * r.width) + x) * 4;
    return (r.radiance[i] + r.radiance[i + 1] + r.radiance[i + 2]) / 3.0F;
}

/// Direct sunlight over n.l per pixel from the denoiser dump (demodulated direct signal, shading
/// normal), with the sun along +Z: about constant where lit, near 0 where shadowed. Negative where
/// n.l is below `grazing`, which the mask does not judge.
[[nodiscard]] std::vector<double> sunMask(const renderer::FrameReadback& r, double grazing = 0.2) {
    const renderer::DenoiserReadback& dn = r.denoiser;
    std::vector<double> mask(std::size_t{r.width} * r.height, -1.0);
    for (std::size_t p = 0; p < mask.size(); ++p) {
        const double cosine = halfToDouble(dn.normal[(p * 4) + 2]);
        if (cosine < grazing) {
            continue;
        }
        double direct = 0.0;
        for (std::size_t c = 0; c < 3; ++c) {
            direct += halfToDouble(dn.direct[(p * 4) + c]) / 3.0;
        }
        mask[p] = direct / cosine;
    }
    return mask;
}

} // namespace

TEST_CASE("B3: cluster LOD draws fewer meshlets without cracks or self-shadow") {
    // A 65 k-triangle unit sphere 6 m away spans about 40 px: at 1 px the cut is several levels
    // up. The sun shines from behind the camera, so the whole visible side is lit and any dark
    // pixel inside it is the coarse surface shadowing itself against the LOD0 BLAS.
    const RendererFixture f;
    const renderer::MeshId sphere = addCookedMesh(f, makeSphere(128, 256));
    const renderer::MaterialId grey = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::Placement at = placeAt({0.0, 0.0, 0.0});
    const std::array instances{
        renderer::InstanceDesc{.mesh = sphere, .material = grey, .current = at, .previous = at}};
    const std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional, .intensity = 10.0F}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 6.0});
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .lights = lights,
                              .indirectLighting = false,
                              .lodPixels = 0.0F,
                              .rtLodPixels = 0.0F};
    const renderer::FrameTarget target{.extent = kExtent,
                                       .readbacks = Readback::Visibility | Readback::Radiance};
    constexpr std::uint32_t kFrames = 16;
    const auto level0 = f.render(frame, target, kFrames);
    const std::uint32_t level0Meshlets = f.renderer->stats().drawnMeshlets;
    frame.lodPixels = 1.0F;
    const auto lod = f.render(frame, target, kFrames);
    const std::uint32_t lodMeshlets = f.renderer->stats().drawnMeshlets;
    CAPTURE(level0Meshlets);
    CAPTURE(lodMeshlets);
    CHECK(lodMeshlets > 0);
    CHECK(4 * lodMeshlets < level0Meshlets);

    // Inside the level-0 silhouette eroded by 1 px: covered at LOD too, and lit alike.
    std::uint32_t inside = 0;
    std::uint32_t cracks = 0;
    std::uint32_t shadowed = 0;
    for (std::size_t y = 1; y + 1 < kExtent.height; ++y) {
        for (std::size_t x = 1; x + 1 < kExtent.width; ++x) {
            if (!covered(level0, x, y) || !covered(level0, x - 1, y) ||
                !covered(level0, x + 1, y) || !covered(level0, x, y - 1) ||
                !covered(level0, x, y + 1)) {
                continue;
            }
            ++inside;
            if (!covered(lod, x, y)) {
                ++cracks;
            } else if (luminance(lod, x, y) < 0.5F * luminance(level0, x, y)) {
                ++shadowed;
            }
        }
    }
    CAPTURE(inside);
    CHECK(inside > 1000);
    CHECK(cracks == 0);
    CHECK(shadowed == 0);
}

TEST_CASE("#289: facets of a cluster LOD do not notch the light terminator") {
    // The sun shines along the view plane, so the terminator crosses the sphere's visible side.
    // Simplified facets tilt away from the smooth surface; every pixel whose shading normal faces
    // the sun must be lit, whichever way its facet leans.
    constexpr platform::Extent kSphereExtent{.width = 256, .height = 256};
    const RendererFixture f;
    const renderer::MeshId sphere = addCookedMesh(f, makeSphere(64, 128));
    const renderer::MaterialId grey = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::Placement at = placeAt({0.0, 0.0, 0.0});
    const std::array instances{
        renderer::InstanceDesc{.mesh = sphere, .material = grey, .current = at, .previous = at}};
    const std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional, .intensity = 10.0F}};
    renderer::CameraDesc camera = cameraAt({2.6, 0.0, 0.0}); // the sun is along +Z
    camera.rotation = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.5F * std::numbers::pi_v<float>);
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .lights = lights,
                                    .indirectLighting = false,
                                    .lodPixels = 4.0F,
                                    .rtLodPixels = 0.0F};
    const auto lod = f.render(
        frame, {.extent = kSphereExtent, .readbacks = Readback::Visibility | Readback::Denoiser},
        16);
    std::vector<double> mask = sunMask(lod, 0.05);
    std::erase_if(mask, [](double m) { return m < 0.0; });
    REQUIRE(mask.size() > 5000);
    std::ranges::sort(mask);
    const double sun = mask[mask.size() / 2];
    const auto dark = std::ranges::lower_bound(mask, 0.5 * sun) - mask.begin();
    CAPTURE(mask.size());
    CAPTURE(sun);
    REQUIRE(sun > 0.0);
    CHECK(dark == 0);
}

TEST_CASE("G-selfhit: a rock drawn at 8 px and traced at BLAS LOD3 keeps its sunlit side lit") {
    // docs/geometry.md §9: raster at tau = 8 px, first over the LOD0 BLAS, then over BLAS LOD3. A
    // Stress-7b rock (displaced icosphere, depth 6, 82 k triangles) is curved everywhere, so every
    // coarse level has a non-zero error. It spans about 190 of 256 px. The sun shines from behind
    // the camera; pixels inside the level-0 silhouette eroded by 1 px that are lit at level 0
    // over the LOD0 BLAS must stay lit. Concave pockets that level 0 already shadows are not
    // counted.
    constexpr platform::Extent kRockExtent{.width = 256, .height = 256};
    const RendererFixture f;
    runtime::MeshBuffers rock = cooker::makeTerrainMesh(cooker::TerrainShape::Rock, 6, 7);
    const renderer::MeshId mesh = addCookedMesh(
        f, {.vertices = std::move(rock.vertices), .indices = std::move(rock.indices)});
    const renderer::MaterialId grey = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::Placement at = placeAt({0.0, 0.0, 0.0});
    const std::array instances{
        renderer::InstanceDesc{.mesh = mesh, .material = grey, .current = at, .previous = at}};
    const std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional, .intensity = 10.0F}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 2.6});
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .lights = lights,
                              .indirectLighting = false,
                              .lodPixels = 0.0F,
                              .rtLodPixels = 0.0F};
    const renderer::FrameTarget target{.extent = kRockExtent,
                                       .readbacks = Readback::Visibility | Readback::Denoiser};
    constexpr std::uint32_t kFrames = 16;
    const auto level0 = f.render(frame, target, kFrames);
    const std::uint32_t level0Meshlets = f.renderer->stats().drawnMeshlets;
    const std::vector<double> before = sunMask(level0);
    std::vector<double> lit;
    for (const double m : before) {
        if (m >= 0.0) {
            lit.push_back(m);
        }
    }
    REQUIRE(lit.size() > 1000);
    std::ranges::nth_element(lit, lit.begin() + static_cast<std::ptrdiff_t>(lit.size() / 2));
    const double sun = lit[lit.size() / 2];
    CAPTURE(sun);
    REQUIRE(sun > 0.0);

    frame.lodPixels = 8.0F;
    for (const float rtLodPixels : {0.0F, 1.0e6F}) { // LOD0, then the coarsest BLAS LOD
        CAPTURE(rtLodPixels);
        frame.rtLodPixels = rtLodPixels;
        const auto lod = f.render(frame, target, kFrames);
        const renderer::GpuStats stats = f.renderer->stats();
        CAPTURE(level0Meshlets);
        CAPTURE(stats.drawnMeshlets);
        CHECK(8 * stats.drawnMeshlets < level0Meshlets);
        CHECK(stats.blasLods ==
              std::vector<std::uint8_t>{static_cast<std::uint8_t>(rtLodPixels > 0.0F ? 3 : 0)});
        const std::vector<double> after = sunMask(lod);
        std::uint32_t judged = 0;
        std::uint32_t shadowed = 0;
        for (std::size_t y = 1; y + 1 < kRockExtent.height; ++y) {
            for (std::size_t x = 1; x + 1 < kRockExtent.width; ++x) {
                const std::size_t p = (y * kRockExtent.width) + x;
                if (!covered(level0, x, y) || !covered(level0, x - 1, y) ||
                    !covered(level0, x + 1, y) || !covered(level0, x, y - 1) ||
                    !covered(level0, x, y + 1) || !covered(lod, x, y) || before[p] < 0.5 * sun ||
                    after[p] < 0.0) {
                    continue;
                }
                ++judged;
                shadowed += after[p] < 0.5 * sun ? 1U : 0U;
            }
        }
        CAPTURE(judged);
        CHECK(judged > 10000);
        CHECK(shadowed == 0);
    }
}

} // namespace kagami::test

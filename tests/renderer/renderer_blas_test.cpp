// SPDX-License-Identifier: Apache-2.0
// 7b B4: BLAS compaction (docs/geometry.md §5.2). Every BLAS is built with AllowCompaction and
// replaced by its compacted copy once the size query reads back: acceleration-structure memory
// drops and a ray-traced shadow renders the same before and after the swap.

#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kExtent{.width = 64, .height = 64};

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

} // namespace
} // namespace kagami::test

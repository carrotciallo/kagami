// SPDX-License-Identifier: Apache-2.0
// What a game changes between two levels or in its settings: materials that go, and the fog grid
// (docs/shipping.md §10).

#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kExtent{.width = 64, .height = 64};

} // namespace

TEST_CASE("a removed material frees its images and its slot" * doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const std::vector<std::vector<std::byte>> mips{std::vector<std::byte>(4, std::byte{255})};
    const renderer::ImageId image =
        value(f.renderer->addImage(
                  {.width = 1, .height = 1, .format = rhi::Format::Rgba8Srgb, .mips = mips}),
              "addImage");
    const renderer::MaterialId kept = f.addMaterial({});
    const renderer::MaterialId removed = f.addMaterial({.baseColor = image});
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const auto draw = [&](renderer::MaterialId material) {
        const std::array instances{
            renderer::InstanceDesc{.mesh = quad, .material = material, .entity = 1}};
        const auto camera = cameraAt({0.0, 0.0, 2.0});
        unwrap(f.device->beginFrame(), "beginFrame");
        return f.renderer->renderFrame(
            {.camera = camera, .previousCamera = camera, .instances = instances},
            {.extent = kExtent});
    };
    unwrap(draw(removed), "draw");
    unwrap(f.renderer->removeMaterial(removed), "remove a material that a frame in flight reads");
    const Result<void> again = f.renderer->removeMaterial(removed);
    REQUIRE_FALSE(again.has_value());
    CHECK((again.error().code == ErrorCode::NotFound));
    unwrap(f.renderer->removeImage(image), "remove its image");
    CHECK_FALSE(draw(removed).has_value());
    unwrap(draw(kept), "draw the other material");
    CHECK(f.addMaterial({}).index() == removed.index());
}

TEST_CASE("the fog grid changes between two frames" * doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    renderer::FrameDesc frame{.camera = camera, .previousCamera = camera};
    frame.fog.density = 0.05F;
    const auto usedMemory = [&] {
        (void)f.render(frame, {.extent = kExtent, .readbacks = Readback::Display}, 4);
        unwrap(f.device->waitIdle(), "waitIdle");
        const auto memory = f.device->memoryStats();
        std::uint64_t used = 0;
        for (const rhi::MemoryCategoryStats& category : memory.categories) {
            used += category.used - category.retiring;
        }
        return used;
    };
    const auto memoryWith = [&](renderer::QualityTier tier) {
        f.renderer->setFogGrid(renderer::qualityFogGrid(tier));
        return usedMemory();
    };
    (void)memoryWith(renderer::QualityTier::Low);
    const std::uint64_t ultra = memoryWith(renderer::QualityTier::Ultra);
    const std::uint64_t low = memoryWith(renderer::QualityTier::Low);
    CHECK(low < ultra);
    CHECK(memoryWith(renderer::QualityTier::Ultra) == ultra);
    CHECK(memoryWith(renderer::QualityTier::Low) == low);
}

} // namespace kagami::test

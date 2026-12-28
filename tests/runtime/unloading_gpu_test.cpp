// SPDX-License-Identifier: Apache-2.0
// The gate of asset unloading (docs/shipping.md §10): changes between the two levels of the diorama
// leave the memory of the GPU where it was.
#include "loading_screen.hpp"
#include "renderer_fixtures.hpp"

#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/simulation_library.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

using runtime::World;

using Usage = std::array<std::uint64_t, rhi::kMemoryCategoryCount>;

/// By category, without what the GPU is about to give back.
[[nodiscard]] Usage usageOf(const rhi::Device& device) {
    Usage usage{};
    std::ranges::transform(
        device.memoryStats().categories, usage.begin(),
        [](const rhi::MemoryCategoryStats& category) { return category.used - category.retiring; });
    return usage;
}

} // namespace

TEST_CASE("20 level changes leave GPU memory where it was") {
    const std::filesystem::path cooked = KAGAMI_DIORAMA_ASSET_DIR;
    const RendererFixture f;
    runtime::AssetLibrary assets = value(runtime::AssetLibrary::open(cooked), "open");
    runtime::SimulationLibrary library = value(runtime::SimulationLibrary::open(cooked), "open");
    World world{value(World::create(runtime::Registry{}, nullptr, &library), "World::create")};
    runtime::FrameBuilder builder =
        value(runtime::FrameBuilder::create(*f.renderer), "FrameBuilder");
    const auto guidOf = [&](std::string_view name) {
        const auto* entry = assets.manifest().findByName(name);
        REQUIRE(entry != nullptr);
        return entry->guid;
    };
    const Guid garden = guidOf("garden");
    const Guid study = guidOf("study");

    // Models of only one of them.
    const Guid spark = parseGuid("5e36604f-5485-59cf-913e-45d2ef38da52").value_or(Guid{});
    const Guid bell = parseGuid("1c9345d0-559c-5ef0-8064-bd6290328b04").value_or(Guid{});

    app::LevelLoader loader;
    const app::LevelLoader::Holders holders{
        .world = world, .assets = assets, .renderer = *f.renderer, .builder = builder};
    const auto change = [&](const Guid& level) {
        loader.request({.scene = level, .keep = {}});
        // One asset per frame. The frames that drew the old level are still in flight.
        for (int frames = 0; !loader.update(holders, 0.0); ++frames) {
            REQUIRE(frames < 1000);
            unwrap(f.device->beginFrame(), "beginFrame");
            unwrap(f.renderer->renderFrame(
                       {}, {.extent = {320, 180}, .scene = renderer::SceneMode::None}),
                   "renderFrame");
        }
        for (int i = 0; i < 8; ++i) {
            world.tick();
            unwrap(f.device->beginFrame(), "beginFrame");
            unwrap(
                f.renderer->renderFrame(value(builder.build(world, assets, *f.renderer), "build"),
                                        {.extent = {320, 180}}),
                "renderFrame");
        }
        return usageOf(*f.device);
    };

    std::vector<Usage> usage;
    std::vector<std::size_t> resident;
    for (int i = 0; i < 20; ++i) {
        usage.push_back(change(i % 2 == 0 ? garden : study));
        resident.push_back(assets.assets().size());
        CHECK_FALSE(assets.find(i % 2 == 0 ? bell : spark).has_value());
        if (i >= 3) { // The first visit of each level also grows what is never freed.
            CAPTURE(i);
            CHECK(usage[usage.size() - 1] == usage[usage.size() - 3]);
            CHECK(resident[resident.size() - 1] == resident[resident.size() - 3]);
        }
    }
    CHECK(usage[18] != usage[19]); // The levels differ, so something was released.
    CHECK(world.scriptErrors().empty());
    unwrap(f.device->waitIdle(), "waitIdle");
}

} // namespace kagami::test

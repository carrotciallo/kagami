// SPDX-License-Identifier: Apache-2.0
#pragma once

// The cooked Stress-7b scene (docs/geometry.md §2) for the Phase 7b gates: device budgets, a
// fixture that renders it through the frame builder, and its camera paths.

#include "renderer_fixtures.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::test {

inline constexpr platform::Extent kStressExtent{.width = 1920, .height = 1080};

/// Stress-7b does not fit the 8 GB tier until B4/B5 and #251: geometry, textures and acceleration
/// structures exceed it, and the emitter table takes 1.15 GB of Staging per frame slot. The load
/// queues 5.3 GB of staging (with the B4 BLAS LOD index lists) that the first frame still holds
/// when it adds the emitter table; #237 flushes a load only once Staging is full.
[[nodiscard]] inline rhi::DeviceDesc stressDevice() {
    auto budgets = rhi::k12GbMemoryBudgets;
    const auto set = [&budgets](rhi::MemoryCategory category, std::uint64_t mib) {
        budgets.at(static_cast<std::size_t>(category)) = mib << 20U;
    };
    set(rhi::MemoryCategory::Geometry, 4096);
    set(rhi::MemoryCategory::Textures, 4096);
    set(rhi::MemoryCategory::AccelerationStructures, 2048);
    set(rhi::MemoryCategory::Staging, 7168);
    return {.memoryBudgets = budgets};
}

/// Loads a cooked scene into the fixture's renderer and asset library.
using SceneLoader = runtime::Registry (*)(renderer::Renderer&, runtime::AssetLibrary&);

/// A loaded world rendered through the FrameBuilder from fixed views.
struct SceneFixture : RendererFixture {
    runtime::AssetLibrary assets;
    runtime::World world;
    runtime::FrameBuilder builder;

    SceneFixture(rhi::DeviceDesc desc, SceneLoader load)
        : RendererFixture(desc),
          world(value(runtime::World::create(load(*renderer, assets)), "World::create")),
          builder(value(runtime::FrameBuilder::create(*renderer), "FrameBuilder")) {}

    /// Renders `frames` frames from a history reset at `view`; readbacks on the last one.
    [[nodiscard]] renderer::FrameReadback render(const renderer::CameraDesc& view,
                                                 renderer::Readback readbacks, std::uint32_t frames,
                                                 bool occlusion, float lodPixels) {
        for (std::uint32_t i = 0; i < frames; ++i) {
            unwrap(device->beginFrame(), "beginFrame");
            renderer::FrameDesc frame = value(builder.build(world, assets, *renderer), "build");
            frame.camera = view;
            frame.previousCamera = view;
            frame.frameIndex = i;
            frame.resetHistory = i == 0;
            frame.occlusionCulling = occlusion;
            frame.lodPixels = lodPixels;
            unwrap(
                renderer->renderFrame(
                    frame, {.extent = kStressExtent,
                            .readbacks = i + 1 == frames ? readbacks : renderer::Readback::None}),
                "renderFrame");
        }
        return value(renderer->readback(), "readback");
    }
};

/// The Stress-7b cook, or nullopt with a message when it was not built.
[[nodiscard]] inline std::optional<std::filesystem::path> stressCook() {
    std::filesystem::path dir = KAGAMI_STRESS7B_ASSET_DIR;
    if (!std::filesystem::exists(dir / "manifest.bin")) {
        MESSAGE("Stress-7b is not cooked; build kagami_stress7b_assets to run this gate");
        return std::nullopt;
    }
    return dir;
}

[[nodiscard]] inline runtime::Registry loadStress(renderer::Renderer& renderer,
                                                  runtime::AssetLibrary& assets) {
    assets = value(runtime::AssetLibrary::open(KAGAMI_STRESS7B_ASSET_DIR), "AssetLibrary::open");
    const runtime::cooked::ManifestEntry* entry = assets.manifest().findByName("stress7b");
    REQUIRE(entry != nullptr);
    return value(assets.loadScene(renderer, entry->guid), "loadScene");
}

/// A camera path of stress7b.cameras.json.
[[nodiscard]] inline std::vector<renderer::CameraDesc> cameraPath(const std::filesystem::path& dir,
                                                                  std::string_view name) {
    const auto bytes = value(platform::readFile(dir / "stress7b.cameras.json"), "cameras");
    std::string text(bytes.size(), '\0');
    std::memcpy(text.data(), bytes.data(), bytes.size());
    const auto frames = value(runtime::readCameraPath(text, name), "camera path");
    std::vector<renderer::CameraDesc> cameras;
    cameras.reserve(frames.size());
    for (const runtime::Camera& c : frames) {
        cameras.push_back({.position = c.position,
                           .rotation = c.rotation,
                           .verticalFov = c.verticalFov,
                           .ev100 = c.ev100});
    }
    return cameras;
}

} // namespace kagami::test

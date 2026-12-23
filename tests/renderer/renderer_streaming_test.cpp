// SPDX-License-Identifier: Apache-2.0
// Texture streaming in the renderer (docs/geometry.md §6.3, Phase 7b B5): a streamed image
// starts at its mip tail, texture feedback asks for the levels its footprint needs, the levels
// the test loads into staging become resident, and the result matches the same image added whole.
// The Textures budget caps the resident levels, a level nobody asked for in 120 frames is
// dropped, and a read can outlive the image it was for.

#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <variant>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kExtent{.width = 128, .height = 128};
constexpr std::uint32_t kSize = 1024;
constexpr std::uint32_t kLevels = 11;
constexpr std::uint32_t kTail = 3; ///< 128 x 128, the first level that always stays resident.
constexpr auto kFormat = rhi::Format::Rgba8Unorm;

/// RGBA8 texels of level `level`, different at every level so that a wrong level shows.
[[nodiscard]] std::vector<std::byte> levelBytes(std::uint32_t level) {
    const std::uint32_t size = kSize >> level;
    std::vector<std::byte> texels;
    texels.reserve(std::size_t{size} * size * 4);
    for (std::uint32_t y = 0; y < size; ++y) {
        for (std::uint32_t x = 0; x < size; ++x) {
            const std::uint32_t h = ((x * 73856093U) ^ (y * 19349663U) ^ (level * 83492791U)) >> 7U;
            texels.insert(texels.end(), {std::byte(h & 0xFFU), std::byte((h >> 8U) & 0xFFU),
                                         std::byte((h >> 16U) & 0xFFU), std::byte{255}});
        }
    }
    return texels;
}

struct Scene {
    std::vector<std::vector<std::byte>> levels; ///< The whole chain.
    renderer::ImageId image;
    renderer::MaterialId material;
    renderer::MeshId quad;
};

/// A 1 m quad textured with the chain, streamed (only the tail given) or whole.
[[nodiscard]] Scene makeScene(const RendererFixture& f, bool streamed) {
    Scene s;
    for (std::uint32_t level = 0; level < kLevels; ++level) {
        s.levels.push_back(levelBytes(level));
    }
    const std::span<const std::vector<std::byte>> given =
        streamed ? std::span(s.levels).subspan(kTail) : std::span(s.levels);
    s.image = value(f.renderer->addImage({.width = kSize,
                                          .height = kSize,
                                          .format = kFormat,
                                          .mips = given,
                                          .name = "streamed",
                                          .mipLevels = kLevels}),
                    "addImage");
    // Emission shows the texels directly in the radiance.
    s.material = f.addMaterial({.emissive = {10.0F, 10.0F, 10.0F},
                                .metallic = 0.0F,
                                .roughness = 0.8F,
                                .baseColor = s.image,
                                .emissiveImage = s.image});
    s.quad = f.addMesh(makeQuad());
    return s;
}

/// The quad seen from `distance` with a field of view that maps its 1024 texels to `pixels`
/// pixels across.
[[nodiscard]] renderer::FrameDesc frameOf(const Scene& s, double distance, double pixels,
                                          std::vector<renderer::InstanceDesc>& instances,
                                          std::vector<renderer::LightDesc>& lights) {
    const auto fov = static_cast<float>(2.0 * std::atan(0.5 * kExtent.height / pixels / distance));
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, distance}, fov);
    instances = {renderer::InstanceDesc{.mesh = s.quad,
                                        .material = s.material,
                                        .current = placeAt({0.0, 0.0, 0.0}),
                                        .previous = placeAt({0.0, 0.0, 0.0})}};
    lights = {renderer::LightDesc{.type = renderer::LightType::Directional, .intensity = 3.0F}};
    return renderer::FrameDesc{
        .camera = camera, .previousCamera = camera, .instances = instances, .lights = lights};
}

/// Loads every requested level from `s.levels` into staging and commits it, as AssetLibrary
/// does with file reads. Returns the requested levels.
std::vector<std::uint32_t> serve(const RendererFixture& f, const Scene& s) {
    std::vector<std::uint32_t> served;
    const std::vector<renderer::ResidencyRequest> requests(f.renderer->residencyRequests().begin(),
                                                           f.renderer->residencyRequests().end());
    for (const renderer::ResidencyRequest& request : requests) {
        const auto& level = std::get<renderer::ImageMip>(request);
        REQUIRE(level.image == s.image);
        REQUIRE(level.bytes == s.levels.at(level.mip).size());
        auto staging = f.renderer->stagingFor(request);
        if (!staging) {
            REQUIRE((staging.error().code == ErrorCode::OutOfMemory));
            break;
        }
        std::ranges::copy(s.levels.at(level.mip), staging->begin());
        f.renderer->commitResidency(request, true);
        served.push_back(level.mip);
    }
    return served;
}

/// Renders and serves requests until nothing is missing or requested; returns every served level.
std::vector<std::uint32_t> settle(const RendererFixture& f, const Scene& s,
                                  const renderer::FrameDesc& desc, std::uint32_t maxFrames) {
    std::vector<std::uint32_t> served;
    for (std::uint32_t i = 0; i < maxFrames; ++i) {
        unwrap(f.device->beginFrame(), "beginFrame");
        renderer::FrameDesc frame = desc;
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        unwrap(f.renderer->renderFrame(frame, {.extent = kExtent}), "renderFrame");
        const std::vector<std::uint32_t> now = serve(f, s);
        served.insert(served.end(), now.begin(), now.end());
        // Feedback reaches the CPU kFramesInFlight frames later.
        const auto stats = f.renderer->stats().textures;
        if (i > 4 && stats.missing == 0 && f.renderer->residencyRequests().empty() && now.empty()) {
            break;
        }
    }
    return served;
}

[[nodiscard]] std::uint64_t texturesUsed(const rhi::Device& device) {
    return device.memoryStats()
        .categories.at(static_cast<std::size_t>(rhi::MemoryCategory::Textures))
        .used;
}

} // namespace

TEST_CASE("B5: a streamed texture loads the levels its feedback asks for" *
          doctest::test_suite("gpu-streaming")) {
    std::vector<renderer::InstanceDesc> instances;
    std::vector<renderer::LightDesc> lights;
    std::vector<float> streamedDisplay;
    {
        const RendererFixture f;
        const Scene s = makeScene(f, true);
        // About one texel per pixel: the feedback asks for level 0.
        const renderer::FrameDesc frame = frameOf(s, 0.5, 1024.0, instances, lights);
        std::vector<std::uint32_t> served = settle(f, s, frame, 64);
        std::ranges::sort(served);
        CHECK(served == std::vector<std::uint32_t>{0, 1, 2});
        const auto stats = f.renderer->stats().textures;
        CHECK(stats.missing == 0);
        CHECK(stats.failedAllocations == 0);
        CHECK(stats.residentBytes == stats.wantedBytes);
        streamedDisplay =
            f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance}).radiance;
    }
    const RendererFixture f;
    const Scene s = makeScene(f, false);
    const renderer::FrameDesc frame = frameOf(s, 0.5, 1024.0, instances, lights);
    const auto whole = f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance});
    CHECK(f.renderer->residencyRequests().empty());
    CHECK(whole.radiance == streamedDisplay);
}

TEST_CASE("the textures of the toon models are streamed as well" *
          doctest::test_suite("gpu-streaming")) {
    for (const bool face : {true, false}) {
        CAPTURE(face);
        const RendererFixture f;
        Scene s = makeScene(f, true);
        const renderer::ToonModel model =
            face ? renderer::ToonModel{renderer::ToonFace{.sdf = s.image}}
                 : renderer::ToonModel{renderer::ToonHair{.shiftImage = s.image}};
        s.material = f.addMaterial({.metallic = 0.0F, .toon = renderer::ToonDesc{.model = model}});
        std::vector<renderer::InstanceDesc> instances;
        std::vector<renderer::LightDesc> lights;
        const renderer::FrameDesc frame = frameOf(s, 0.5, 1024.0, instances, lights);
        lights.front().toonKey = true;
        std::vector<std::uint32_t> served = settle(f, s, frame, 64);
        std::ranges::sort(served);
        CHECK(served == std::vector<std::uint32_t>{0, 1, 2});
    }
}

TEST_CASE("B5: the Textures budget caps the streamed levels" *
          doctest::test_suite("gpu-streaming")) {
    // Levels 1.. (about 1.4 MiB) fit after the 384 KiB headroom; level 0 (4 MiB more) does not.
    constexpr std::uint64_t kBudget = std::uint64_t{3} << 20U;
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(static_cast<std::size_t>(rhi::MemoryCategory::Textures)) = kBudget;
    const RendererFixture f({.memoryBudgets = budgets});
    const Scene s = makeScene(f, true);
    std::vector<renderer::InstanceDesc> instances;
    std::vector<renderer::LightDesc> lights;
    const renderer::FrameDesc desc = frameOf(s, 0.5, 1024.0, instances, lights);
    std::vector<std::uint32_t> served;
    for (std::uint32_t i = 0; i < 24; ++i) {
        unwrap(f.device->beginFrame(), "beginFrame");
        renderer::FrameDesc frame = desc;
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        unwrap(f.renderer->renderFrame(frame, {.extent = kExtent}), "renderFrame");
        const std::vector<std::uint32_t> now = serve(f, s);
        served.insert(served.end(), now.begin(), now.end());
        CHECK(texturesUsed(*f.device) <= kBudget);
        CHECK(f.renderer->stats().textures.failedAllocations == 0);
    }
    std::ranges::sort(served);
    CHECK(served == std::vector<std::uint32_t>{1, 2});
    const auto stats = f.renderer->stats().textures;
    CHECK(stats.missing == 1);
    CHECK(stats.residentBytes < stats.wantedBytes);
}

TEST_CASE("B5: levels no feedback asks for are dropped after the hold" *
          doctest::test_suite("gpu-streaming")) {
    const RendererFixture f;
    const Scene s = makeScene(f, true);
    std::vector<renderer::InstanceDesc> instances;
    std::vector<renderer::LightDesc> lights;
    (void)settle(f, s, frameOf(s, 0.5, 1024.0, instances, lights), 64);
    const std::uint64_t full = f.renderer->stats().textures.residentBytes;
    // 32 texels per pixel: the feedback asks for level 5, inside the tail.
    const renderer::FrameDesc far = frameOf(s, 0.5, 32.0, instances, lights);
    std::uint32_t evicted = 0;
    for (std::uint32_t i = 0; i < 140; ++i) {
        unwrap(f.device->beginFrame(), "beginFrame");
        renderer::FrameDesc frame = far;
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        unwrap(f.renderer->renderFrame(frame, {.extent = kExtent}), "renderFrame");
        CHECK(f.renderer->residencyRequests().empty());
        evicted += f.renderer->stats().textures.evicted;
        // The hold keeps every level for 120 frames.
        if (i < 100) {
            CHECK(evicted == 0);
        }
    }
    CHECK(evicted == kTail);
    const auto stats = f.renderer->stats().textures;
    CHECK(stats.residentBytes < full);
    CHECK(stats.residentBytes == stats.wantedBytes);
}

TEST_CASE("B5: a read in flight outlives the image it was for" *
          doctest::test_suite("gpu-streaming")) {
    const RendererFixture f;
    const Scene s = makeScene(f, true);
    std::vector<renderer::InstanceDesc> instances;
    std::vector<renderer::LightDesc> lights;
    const renderer::FrameDesc desc = frameOf(s, 0.5, 1024.0, instances, lights);
    for (std::uint32_t i = 0; i < 8 && f.renderer->residencyRequests().empty(); ++i) {
        unwrap(f.device->beginFrame(), "beginFrame");
        renderer::FrameDesc frame = desc;
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        unwrap(f.renderer->renderFrame(frame, {.extent = kExtent}), "renderFrame");
    }
    REQUIRE_FALSE(f.renderer->residencyRequests().empty());
    const renderer::ResidencyRequest request = f.renderer->residencyRequests().front();
    const std::span<std::byte> staging = value(f.renderer->stagingFor(request), "stagingFor");
    unwrap(f.renderer->updateMaterial(s.material, {.metallic = 0.0F}), "updateMaterial");
    unwrap(f.renderer->removeImage(s.image), "removeImage");
    // The read finishes after the removal.
    std::ranges::fill(staging, std::byte{0x7F});
    f.renderer->commitResidency(request, true);
    unwrap(f.device->beginFrame(), "beginFrame");
    renderer::FrameDesc frame = desc;
    frame.frameIndex = 8;
    unwrap(f.renderer->renderFrame(frame, {.extent = kExtent}), "renderFrame");
    CHECK(f.renderer->residencyRequests().empty());
    CHECK(f.renderer->stats().textures.residentBytes == 0);
}

} // namespace kagami::test

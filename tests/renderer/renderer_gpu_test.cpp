// SPDX-License-Identifier: Apache-2.0
// Renderer GPU tests: VisBuffer ids and culling, picking in a large world, and analytic lighting
// references (furnace, Lambertian plane).

#include "renderer_fixtures.hpp"

#include <kagami/shader_lib/passes.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>
#include <span>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kExtent{.width = 64, .height = 64};

[[nodiscard]] std::uint32_t instanceAt(const renderer::FrameReadback& r, std::uint32_t x,
                                       std::uint32_t y) {
    return r.visibility[((std::size_t{y} * r.width) + x) * 2];
}

[[nodiscard]] std::array<float, 3> radianceAt(const renderer::FrameReadback& r, std::uint32_t x,
                                              std::uint32_t y) {
    const std::size_t i = ((std::size_t{y} * r.width) + x) * 4;
    return {r.radiance[i], r.radiance[i + 1], r.radiance[i + 2]};
}

[[nodiscard]] std::uint64_t transientBytes(const renderer::GpuStats& stats) {
    return stats.memory.categories[static_cast<std::size_t>(rhi::MemoryCategory::TransientTargets)]
        .used;
}

/// Two front-facing quads and one back-facing quad in front of a camera at `origin` + 2 m Z.
struct QuadScene {
    std::array<renderer::InstanceDesc, 3> instances;
    renderer::FrameDesc frame;

    QuadScene(const RendererFixture& f, Vec3d origin, bool thirdFacesCamera) {
        const renderer::MeshId quad = f.addMesh(makeQuad());
        const renderer::MaterialId material =
            f.addMaterial({.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}});
        const auto at = [&](double x, double y) {
            return Vec3d{origin.x + x, origin.y + y, origin.z};
        };
        const Quat away = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, kPi);
        const std::array<renderer::Placement, 3> placements{
            placeAt(at(-0.4, 0.0), {0.5F, 0.5F, 1.0F}), placeAt(at(0.4, 0.0), {0.5F, 0.5F, 1.0F}),
            placeAt(at(0.0, 0.6), {0.5F, 0.5F, 1.0F}, thirdFacesCamera ? Quat{} : away)};
        for (std::size_t i = 0; i < instances.size(); ++i) {
            instances[i] = renderer::InstanceDesc{.mesh = quad,
                                                  .material = material,
                                                  .entity = 100 + static_cast<std::uint32_t>(i),
                                                  .current = placements[i],
                                                  .previous = placements[i]};
        }
        const renderer::CameraDesc camera = cameraAt({origin.x, origin.y, origin.z + 2.0});
        frame = renderer::FrameDesc{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .directLighting = false,
                                    .indirectLighting = false};
    }
};

} // namespace

TEST_CASE("destroying a renderer retires its frame histories on a surviving device" *
          doctest::test_suite("gpu-smoke")) {
    RendererFixture f;
    f.renderer.reset();
    unwrap(f.device->waitIdle(), "retire initial renderer");
    const auto baseline = f.device->memoryStats();
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    const auto placement = placeAt({});

    const auto probeDescriptorSlots = [&] {
        // Hold each allocation so a leaked slot in this range pushes the highest index up.
        // The probe covers more slots than the small frame below uses at once.
        std::array<rhi::TextureHandle, 128> probes;
        std::array<std::uint32_t, 2> highest{};
        for (auto& probe : probes) {
            probe = value(f.device->createTexture(
                              {.width = 1,
                               .height = 1,
                               .format = rhi::Format::Rgba16Float,
                               .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Storage}),
                          "allocate descriptor probe");
            highest[0] = std::max(highest[0], f.device->sampledIndex(probe));
            highest[1] = std::max(highest[1], f.device->storageIndex(probe));
        }
        for (const auto probe : probes) {
            f.device->destroyTexture(probe);
        }
        unwrap(f.device->waitIdle(), "retire descriptor probes");
        return highest;
    };
    const auto baselineSlots = probeDescriptorSlots();

    for (const bool taau : {false, true}) {
        CAPTURE(taau);
        f.renderer =
            value(renderer::Renderer::create(*f.device, {.shaderDirectory = KAGAMI_SHADER_DIR}),
                  "recreate renderer");
        const renderer::InstanceDesc glass{
            .mesh = f.addMesh(makeQuad()),
            .material = f.addMaterial({.metallic = 0.0F, .roughness = 0.1F, .transmission = 1.0F}),
            .current = placement,
            .previous = placement};
        renderer::FrameDesc frame{
            .camera = camera, .previousCamera = camera, .instances = std::span(&glass, 1)};
        if (taau) {
            frame.upscaling = renderer::Taau{.renderScale = 0.5F};
        }
        (void)f.render(frame, {.extent = kExtent, .readbacks = Readback::Display});
        f.renderer.reset();
        unwrap(f.device->waitIdle(), "retire frame histories");
        const auto current = f.device->memoryStats();
        for (std::size_t i = 0; i < baseline.categories.size(); ++i) {
            CAPTURE(i);
            CHECK(current.categories.at(i).used == baseline.categories.at(i).used);
        }
        CHECK(probeDescriptorSlots() == baselineSlots);
    }
}

TEST_CASE("failed readback growth preserves the last submitted pixels" *
          doctest::test_suite("gpu-smoke")) {
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(static_cast<std::size_t>(rhi::MemoryCategory::Staging)) = 1U << 20U;
    RendererFixture f({.memoryBudgets = budgets});
    const QuadScene scene(f, {}, false);
    const renderer::FrameTarget small{.extent = kExtent, .readbacks = Readback::Display};
    const auto initial = f.render(scene.frame, small);
    REQUIRE_FALSE(initial.display.empty());
    const auto initialSlot = f.device->frameIndex() % rhi::kFramesInFlight;

    // The staging budget rejects these planes on either frame slot, without a driver OOM.
    const renderer::FrameTarget large{.extent = {256, 256},
                                      .readbacks = Readback::Radiance | Readback::Display};
    for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
        CAPTURE(i);
        unwrap(f.device->beginFrame(), "begin failed readback frame");
        const auto failed = f.renderer->renderFrame(scene.frame, large);
        REQUIRE_FALSE(failed.has_value());
        REQUIRE((failed.error().code == ErrorCode::OutOfMemory));
        const auto retained = value(f.renderer->readback(), "read the last submitted frame");
        CHECK(retained.width == initial.width);
        CHECK(retained.height == initial.height);
        CHECK(retained.display == initial.display);
    }
    CHECK(f.device->frameIndex() % rhi::kFramesInFlight == initialSlot);
    const auto recovered = f.render(scene.frame, small);
    CHECK(recovered.display == initial.display);
}

TEST_CASE("readbacks reserve only the requested planes on each frame slot" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const QuadScene scene(f, {}, false);
    constexpr platform::Extent kReadbackExtent{.width = 65, .height = 63};
    constexpr std::uint64_t kPixels = std::uint64_t{kReadbackExtent.width} * kReadbackExtent.height;
    constexpr std::uint64_t kPickBytes = 32; // PickResult ABI.
    constexpr auto kStaging = static_cast<std::size_t>(rhi::MemoryCategory::Staging);
    const auto stagingBytes = [&] { return f.device->memoryStats().categories.at(kStaging).used; };
    for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
        unwrap(f.device->beginFrame(), "begin warmup frame");
        unwrap(f.renderer->renderFrame(scene.frame, {.extent = kReadbackExtent}),
               "warm up readback slot");
    }
    unwrap(f.device->waitIdle(), "drain warmup");
    const auto baseline = stagingBytes();

    const auto chargedBytes = [&](std::uint64_t size) {
        const auto buffer =
            value(f.device->createBuffer(
                      {.size = size,
                       .usage = rhi::BufferUsage::TransferDst | rhi::BufferUsage::Storage,
                       .location = rhi::MemoryLocation::Readback,
                       .category = rhi::MemoryCategory::Staging}),
                  "measure readback allocation charge");
        const auto bytes = stagingBytes() - baseline;
        f.device->destroyBuffer(buffer);
        unwrap(f.device->waitIdle(), "retire measurement buffer");
        return bytes;
    };
    const auto pickCharge = chargedBytes(kPickBytes);
    // Display is four bytes per pixel. The following RG32 motion plane needs four bytes of padding.
    const auto combinedCharge = chargedBytes((kPixels * 12) + 4 + kPickBytes);

    renderer::FrameTarget target{
        .extent = kReadbackExtent, .readbacks = Readback::Pick, .pickPixel = {44, 31}};
    const auto picked = f.render(scene.frame, target);
    REQUIRE(picked.pick.has_value());
    CHECK(picked.pick.value_or(renderer::PickHit{}).entity == 101);
    CHECK(picked.display.empty());
    CHECK(picked.motion.empty());
    CHECK(stagingBytes() - baseline == pickCharge);

    target.readbacks = Readback::Display | Readback::Motion | Readback::Pick;
    const auto combined = f.render(scene.frame, target);
    REQUIRE(combined.pick.has_value());
    CHECK(combined.pick.value_or(renderer::PickHit{}).entity == 101);
    CHECK(combined.display.size() == kPixels);
    CHECK(combined.motion.size() == kPixels * 2);
    CHECK(combined.radiance.empty());
    CHECK(stagingBytes() - baseline == pickCharge + combinedCharge);

    target.readbacks = Readback::Pick;
    CHECK(f.render(scene.frame, target).pick.has_value());
    CHECK(stagingBytes() - baseline == pickCharge + combinedCharge);
}

TEST_CASE("radiance cache creation retries after the staging allocation fails" *
          doctest::test_suite("gpu-smoke")) {
    constexpr auto kCategory = rhi::MemoryCategory::TransientTargets;
    constexpr auto kBudgetIndex = static_cast<std::size_t>(kCategory);
    constexpr std::uint64_t kCacheTable = std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheSlot);
    constexpr std::uint64_t kCacheStaging =
        std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheStaging);
    constexpr std::uint64_t kMargin = 8U << 20U;
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(kBudgetIndex) = kCacheTable + kCacheStaging + kMargin;
    auto device = createDevice({.memoryBudgets = budgets});
    auto renderer =
        value(renderer::Renderer::create(*device, {.shaderDirectory = KAGAMI_SHADER_DIR}),
              "create renderer");
    const auto pressure =
        value(device->createBuffer(
                  {.size = kMargin * 2, .usage = rhi::BufferUsage::Storage, .category = kCategory}),
              "reserve transient budget");
    const auto baseline = device->memoryStats().categories.at(kBudgetIndex).used;

    const auto camera = cameraAt({0.0, 0.0, 2.0});
    const renderer::FrameDesc frame{.camera = camera, .previousCamera = camera};
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Display};
    for (std::uint32_t attempt = 0; attempt < 2; ++attempt) {
        CAPTURE(attempt);
        unwrap(device->beginFrame(), "begin budget-limited frame");
        const auto result = renderer->renderFrame(frame, target);
        REQUIRE_FALSE(result.has_value());
        REQUIRE((result.error().code == ErrorCode::OutOfMemory));
        unwrap(device->waitIdle(), "retire the partial cache");
        REQUIRE(device->memoryStats().categories.at(kBudgetIndex).used == baseline);
    }

    device->destroyBuffer(pressure);
    unwrap(device->waitIdle(), "release transient budget");
    unwrap(device->beginFrame(), "begin recovery frame");
    unwrap(renderer->renderFrame(frame, target), "recreate both cache buffers");
    CHECK_FALSE(value(renderer->readback(), "read recovered frame").display.empty());
    renderer.reset();
    unwrap(device->waitIdle(), "retire renderer");
    requireCleanValidation(*device);
}

TEST_CASE("accumulation retries after the second history texture fails" *
          doctest::test_suite("gpu-smoke")) {
    constexpr auto kCategory = rhi::MemoryCategory::TransientTargets;
    constexpr auto kBudgetIndex = static_cast<std::size_t>(kCategory);
    constexpr std::uint64_t kBudget = 96U << 20U;
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(kBudgetIndex) = kBudget;
    auto device = createDevice({.memoryBudgets = budgets});
    auto renderer =
        value(renderer::Renderer::create(*device, {.shaderDirectory = KAGAMI_SHADER_DIR}),
              "create renderer");
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    renderer::FrameDesc frame{.camera = camera, .previousCamera = camera};
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Display};
    unwrap(device->beginFrame(), "begin temporal frame");
    unwrap(renderer->renderFrame(frame, target), "warm up shared histories");
    unwrap(device->waitIdle(), "finish temporal frame");

    const auto used = [&] { return device->memoryStats().categories.at(kBudgetIndex).used; };
    const auto baseline = used();
    const auto probe = value(device->createTexture({.width = kExtent.width,
                                                    .height = kExtent.height,
                                                    .format = rhi::Format::Rgba32Float,
                                                    .usage = rhi::TextureUsage::Storage,
                                                    .category = kCategory}),
                             "measure one accumulation texture");
    const auto textureBytes = used() - baseline;
    device->destroyTexture(probe);
    unwrap(device->waitIdle(), "retire accumulation probe");
    const auto headroom = textureBytes + (textureBytes / 2);
    REQUIRE(kBudget > used() + headroom);
    const auto pressure = value(device->createBuffer({.size = kBudget - used() - headroom,
                                                      .usage = rhi::BufferUsage::Storage,
                                                      .category = kCategory}),
                                "leave room for only one accumulation texture");
    const auto constrained = used();
    REQUIRE(kBudget - constrained >= textureBytes);
    REQUIRE(kBudget - constrained < 2 * textureBytes);

    frame.accumulation = renderer::Accumulation::Mean;
    unwrap(device->beginFrame(), "begin budget-limited mean frame");
    const auto result = renderer->renderFrame(frame, target);
    REQUIRE_FALSE(result.has_value());
    REQUIRE((result.error().code == ErrorCode::OutOfMemory));
    unwrap(device->waitIdle(), "retire partial accumulation history");
    REQUIRE(used() == constrained);

    device->destroyBuffer(pressure);
    unwrap(device->waitIdle(), "release transient budget");
    unwrap(device->beginFrame(), "begin mean recovery frame");
    unwrap(renderer->renderFrame(frame, target), "recreate both accumulation textures");
    CHECK_FALSE(value(renderer->readback(), "read recovered frame").display.empty());
    renderer.reset();
    unwrap(device->waitIdle(), "retire renderer");
    requireCleanValidation(*device);
}

TEST_CASE("A13: history groups roll back a partial allocation and can retry" *
          doctest::test_suite("gpu-smoke")) {
    enum class Group : std::uint8_t { Taau, Fog, Reservoirs, Denoiser, Refraction };
    auto group = Group::Taau;
    SUBCASE("TAAU resize") {
        group = Group::Taau;
    }
    SUBCASE("first fog frame") {
        group = Group::Fog;
    }
    SUBCASE("reservoir resize") {
        group = Group::Reservoirs;
    }
    SUBCASE("first denoised frame") {
        group = Group::Denoiser;
    }
    SUBCASE("first refracted frame") {
        group = Group::Refraction;
    }

    const bool fog = group == Group::Fog;
    constexpr std::uint64_t kBudget = 128U << 20U;
    const auto category =
        fog ? rhi::MemoryCategory::Textures : rhi::MemoryCategory::TransientTargets;
    const auto bucket = static_cast<std::size_t>(category);
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(bucket) = kBudget;
    const RendererFixture f({.memoryBudgets = budgets}, {.shaderDirectory = KAGAMI_SHADER_DIR,
                                                         .fogGrid = renderer::FogGrid::Medium});
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    renderer::FrameDesc frame{.camera = camera, .previousCamera = camera};
    renderer::InstanceDesc instance;
    renderer::MaterialId glass;
    switch (group) {
    case Group::Taau:
        frame.upscaling = renderer::Taau{.renderScale = 0.5F};
        break;
    case Group::Denoiser:
        frame.accumulation = renderer::Accumulation::Mean;
        break;
    case Group::Refraction:
        instance = {.mesh = f.addMesh(makeQuad()),
                    .material = f.addMaterial({}),
                    .current = placeAt({}),
                    .previous = placeAt({})};
        glass = f.addMaterial({.metallic = 0.0F, .roughness = 0.1F, .transmission = 1.0F});
        frame.instances = std::span(&instance, 1);
        break;
    case Group::Fog:
    case Group::Reservoirs:
        break;
    }
    constexpr renderer::FrameTarget kInitial{.extent = kExtent, .readbacks = Readback::Display};
    (void)f.render(frame, kInitial);
    unwrap(f.device->waitIdle(), "finish warmup");

    const auto used = [&] { return f.device->memoryStats().categories.at(bucket).used; };
    const auto baseline = used();
    constexpr platform::Extent kLarge{.width = 256, .height = 256};
    std::uint64_t firstBytes = 0;
    if (group == Group::Reservoirs) {
        const auto probe =
            value(f.device->createBuffer(
                      {.size = std::uint64_t{kLarge.width} * kLarge.height * sizeof(gpu::DiHistory),
                       .usage = rhi::BufferUsage::Storage,
                       .category = category}),
                  "measure a DI replacement");
        firstBytes = used() - baseline;
        f.device->destroyBuffer(probe);
    } else {
        auto extent = group == Group::Taau ? kLarge : kExtent;
        if (fog) {
            extent = {gpu::kFroxelWidth / 2, gpu::kFroxelHeight / 2};
        }
        auto usage = rhi::TextureUsage::Storage;
        if (fog || group == Group::Taau) {
            usage |= rhi::TextureUsage::Sampled;
        }
        const auto probe = value(f.device->createTexture({.width = extent.width,
                                                          .height = extent.height,
                                                          .depth = fog ? gpu::kFroxelDepth : 1U,
                                                          .format = group == Group::Refraction
                                                                        ? rhi::Format::Rgba32Float
                                                                        : rhi::Format::Rgba16Float,
                                                          .usage = usage,
                                                          .category = category}),
                                 "measure the first replacement texture");
        firstBytes = used() - baseline;
        f.device->destroyTexture(probe);
    }
    unwrap(f.device->waitIdle(), "retire the probe");
    const std::uint64_t fit = fog ? 2U : 1U;
    const auto headroom = (fit * firstBytes) + (firstBytes / 2);
    REQUIRE(kBudget > baseline + headroom);
    const auto pressure = value(f.device->createBuffer({.size = kBudget - baseline - headroom,
                                                        .usage = rhi::BufferUsage::Storage,
                                                        .category = category}),
                                "leave budget for only part of the set");
    const auto constrained = used();
    REQUIRE(kBudget - constrained >= fit * firstBytes);
    REQUIRE(kBudget - constrained < (fit + 1) * firstBytes);

    auto target = kInitial;
    switch (group) {
    case Group::Taau:
    case Group::Reservoirs:
        target.extent = kLarge;
        break;
    case Group::Fog:
        frame.fog.density = 0.06F;
        break;
    case Group::Denoiser:
        frame.accumulation = renderer::Accumulation::Temporal;
        break;
    case Group::Refraction:
        instance.material = glass;
        break;
    }
    unwrap(f.device->beginFrame(), "begin constrained frame");
    const auto failed = f.renderer->renderFrame(frame, target);
    REQUIRE_FALSE(failed.has_value());
    REQUIRE((failed.error().code == ErrorCode::OutOfMemory));
    unwrap(f.device->waitIdle(), "retire failed allocations");
    REQUIRE(used() == constrained);

    f.device->destroyBuffer(pressure);
    unwrap(f.device->waitIdle(), "release budget pressure");
    CHECK(f.render(frame, target).display.size() ==
          std::size_t{target.extent.width} * target.extent.height);
    requireCleanValidation(*f.device);
}

TEST_CASE("visbuffer writes instance ids and culls back faces") {
    for (const bool thirdFacesCamera : {false, true}) {
        CAPTURE(thirdFacesCamera);
        const RendererFixture f;
        const QuadScene scene(f, {}, thirdFacesCamera);
        const auto r = f.render(
            scene.frame, {.extent = kExtent, .readbacks = Readback::Visibility | Readback::Motion});
        // Projected centers: x = 32 +- 11.7 px for the side quads; the top quad spans y 7..21.
        CHECK(instanceAt(r, 20, 32) == 0);
        CHECK(instanceAt(r, 44, 32) == 1);
        CHECK(instanceAt(r, 32, 14) == (thirdFacesCamera ? 2U : gpu::kInvalidInstance));
        CHECK(instanceAt(r, 1, 1) == gpu::kInvalidInstance);
        CHECK(instanceAt(r, 32, 60) == gpu::kInvalidInstance);
        // Static scene and camera: zero motion everywhere covered.
        CHECK(std::abs(r.motion[((32 * std::size_t{64}) + 20) * 2]) < 1.0e-3F);
    }
}

TEST_CASE("pick resolves entity and absolute position far from the origin") {
    // 10'000 km out: camera-relative rendering keeps millimetre precision (Charter §6.3).
    const Vec3d origin{1.0e7, -2.5e6, 4.0e6};
    const RendererFixture f;
    const QuadScene scene(f, origin, true);
    const auto r = f.render(scene.frame, {.extent = kExtent,
                                          .readbacks = Readback::Visibility | Readback::Pick,
                                          .pickPixel = {44, 32}});
    CHECK(instanceAt(r, 20, 32) == 0);
    REQUIRE(r.pick.has_value());
    const renderer::PickHit pick = r.pick.value_or(renderer::PickHit{});
    CHECK(pick.hit);
    CHECK(pick.entity == 101);
    // Pixel 44 is ~0.01 m left of the quad center at x = +0.4.
    CHECK(std::abs(pick.position.x - (origin.x + 0.4)) < 0.05);
    CHECK(std::abs(pick.position.y - origin.y) < 0.05);
    CHECK(std::abs(pick.position.z - origin.z) < 1.0e-3);

    // Under TAAU at half resolution the pick traces the same unjittered native ray.
    renderer::FrameDesc upscaledFrame = scene.frame;
    upscaledFrame.upscaling = renderer::Taau{.renderScale = 0.5F};
    const auto u = f.render(
        upscaledFrame, {.extent = kExtent, .readbacks = Readback::Pick, .pickPixel = {44, 32}});
    const renderer::PickHit upscaled = u.pick.value_or(renderer::PickHit{});
    CHECK(upscaled.entity == pick.entity);
    CHECK(std::abs(upscaled.position.x - pick.position.x) < 1.0e-3);
    CHECK(std::abs(upscaled.position.y - pick.position.y) < 1.0e-3);
    CHECK(std::abs(upscaled.position.z - pick.position.z) < 1.0e-3);
}

TEST_CASE("depth readback preserves Reverse-Z and the nearest surface at odd extents" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const auto quad = f.addMesh(makeQuad());
    const auto material = f.addMaterial({});
    const auto far = placeAt({});
    const auto near = placeAt({0.0, 0.0, 0.5});
    const std::array instances{
        renderer::InstanceDesc{
            .mesh = quad, .material = material, .entity = 42, .current = far, .previous = far},
        renderer::InstanceDesc{
            .mesh = quad, .material = material, .entity = 84, .current = near, .previous = near}};
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .directLighting = false,
                                    .indirectLighting = false};
    const auto result =
        f.render(frame,
                 {.extent = {65, 63},
                  .readbacks = Readback::Depth | Readback::Visibility | Readback::Display |
                               Readback::Pick | Readback::Motion | Readback::Radiance,
                  .pickPixel = {32, 31}},
                 3);
    REQUIRE(result.depth.size() == 65 * 63);
    CHECK(result.display.size() == result.depth.size());
    CHECK(result.motion.size() == result.depth.size() * 2);
    CHECK(result.radiance.size() == result.depth.size() * 4);
    CHECK(instanceAt(result, 32, 31) == 1);
    CHECK(result.depth[(31 * std::size_t{65}) + 32] == doctest::Approx(camera.nearPlane / 1.5F));
    CHECK(result.depth[0] == 0.0F);
    CHECK(std::ranges::all_of(result.depth,
                              [](float z) { return std::isfinite(z) && z >= 0.0F && z <= 1.0F; }));
    REQUIRE(result.pick.has_value());
    const auto pick = result.pick.value_or(renderer::PickHit{});
    CHECK(pick.entity == 84);
    CHECK(pick.position.z == doctest::Approx(0.5));
}

TEST_CASE("white furnace: a convex Lambertian sphere matches the environment") {
    const RendererFixture f;
    const renderer::MeshId sphere = f.addMesh(makeSphere(48, 96));
    const renderer::MaterialId white = f.addMaterial(
        {.baseColorFactor = {1.0F, 1.0F, 1.0F, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement place = placeAt({});
    const std::array instances{renderer::InstanceDesc{
        .mesh = sphere, .material = white, .current = place, .previous = place}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 4.0});
    constexpr float kEnvironment = 1.0F; // A5a: uniform L = 1.
    const renderer::FrameDesc frame{
        .camera = camera,
        .previousCamera = camera,
        .instances = instances,
        .environment = {.radiance = {kEnvironment, kEnvironment, kEnvironment}},
        .accumulation = renderer::Accumulation::Converge};
    // A5a: 256-frame 1/N accumulation, pre-DRT linear Rec.2020.
    const auto r = f.render(
        frame, {.extent = kExtent, .readbacks = Readback::Radiance | Readback::Visibility}, 256);
    std::uint32_t covered = 0;
    double sum = 0.0;
    float worst = 0.0F;
    for (std::uint32_t y = 0; y < kExtent.height; ++y) {
        for (std::uint32_t x = 0; x < kExtent.width; ++x) {
            if (instanceAt(r, x, y) != 0) {
                continue;
            }
            ++covered;
            for (const float c : radianceAt(r, x, y)) {
                sum += c;
                worst = std::max(worst, std::abs(c - kEnvironment) / kEnvironment);
            }
        }
    }
    REQUIRE(covered > 500);
    CHECK(std::abs((sum / (3.0 * covered)) - kEnvironment) <= 0.01); // The A5a criterion.
    CHECK(worst < 1.0e-3F); // Stronger: every sphere pixel, since each sample is exact.
}

TEST_CASE("directional light on a Lambertian plane matches albedo * E / pi") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    constexpr float kAlbedo = 0.5F;
    constexpr float kIlluminance = 10.0F;
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {kAlbedo, kAlbedo, kAlbedo, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement place = placeAt({}, {10.0F, 10.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = gray, .current = place, .previous = place}};
    // Light travels along -Z: normal incidence on the +Z-facing plane.
    const std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional, .intensity = kIlluminance}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .lights = lights,
                                    .accumulation = renderer::Accumulation::Converge};
    const auto r = f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance}, 2);
    const float expected = kAlbedo * kIlluminance / std::numbers::pi_v<float>;
    for (const auto& [x, y] : {std::pair{32U, 32U}, std::pair{5U, 5U}, std::pair{60U, 40U}}) {
        CAPTURE(x);
        CAPTURE(y);
        for (const float c : radianceAt(r, x, y)) {
            CHECK(c == doctest::Approx(expected).epsilon(1.0e-3));
        }
    }
}

TEST_CASE("point light on a Lambertian plane falls off with the inverse square") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    constexpr float kAlbedo = 0.5F;
    constexpr float kIntensity = 100.0F; // cd
    constexpr double kHeight = 1.0;      // Light above the +Z-facing plane, meters.
    constexpr double kCamera = 3.0;
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {kAlbedo, kAlbedo, kAlbedo, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement place = placeAt({}, {20.0F, 20.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = gray, .current = place, .previous = place}};
    const std::array lights{renderer::LightDesc{.type = renderer::LightType::Spot,
                                                .placement = placeAt({0.0, 0.0, kHeight}),
                                                .intensity = kIntensity,
                                                .outerConeAngle = kPi}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, kCamera});
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .lights = lights,
                                    .accumulation = renderer::Accumulation::Converge};
    // Converge jitters primary rays over the pixel; 64 frames average the footprint down to its
    // center value, which the expectation below uses.
    const auto r = f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance}, 64);
    const double tanHalf = std::tan(0.5 * double{camera.verticalFov});
    const double aspect = double{kExtent.width} / kExtent.height;
    for (const auto& [x, y] : {std::pair{32U, 24U}, std::pair{44U, 30U}, std::pair{8U, 6U}}) {
        // Plane point under the pixel center, then E = I cos(theta) / r^2 = I h / r^3.
        const double px = (((2.0 * (x + 0.5)) / kExtent.width) - 1.0) * tanHalf * aspect * kCamera;
        const double py = (1.0 - ((2.0 * (y + 0.5)) / kExtent.height)) * tanHalf * kCamera;
        const double r2 = (px * px) + (py * py) + (kHeight * kHeight);
        const double expected =
            kAlbedo / std::numbers::pi * kIntensity * kHeight / (r2 * std::sqrt(r2));
        CAPTURE(x);
        CAPTURE(y);
        for (const float c : radianceAt(r, x, y)) {
            CHECK(c == doctest::Approx(expected).epsilon(0.01)); // A5b: within 1 %.
        }
    }
}

TEST_CASE("dynamic resolution steps between 0.5 and the nominal scale without reallocating") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    constexpr float kAlbedo = 0.5F;
    constexpr float kIlluminance = 10.0F;
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {kAlbedo, kAlbedo, kAlbedo, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement place = placeAt({}, {10.0F, 10.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = gray, .current = place, .previous = place}};
    const std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional, .intensity = kIlluminance}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    renderer::FrameDesc frame{
        .camera = camera, .previousCamera = camera, .instances = instances, .lights = lights};
    constexpr platform::Extent kNative{.width = 128, .height = 128};

    // An unreachable budget walks the scale down to 0.5 (64 px), a generous one back up to the
    // nominal 0.75 (96 px); each step waits for the timings of its own scale (4 frames).
    std::vector<std::uint32_t> widths;
    std::uint64_t memory = 0;
    for (std::uint32_t i = 0; i < 120; ++i) {
        const float budget = i < 60 ? 1.0e-4F : 1.0e3F;
        frame.upscaling = renderer::Taau{.renderScale = 0.75F, .lightingBudgetMs = budget};
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        unwrap(f.device->beginFrame(), "beginFrame");
        const Readback readbacks = i + 1 == 120 ? Readback::Radiance : Readback::None;
        unwrap(f.renderer->renderFrame(frame, {.extent = kNative, .readbacks = readbacks}),
               "renderFrame");
        const renderer::GpuStats stats = f.renderer->stats();
        widths.push_back(stats.internalExtent.width);
        if (i == 10) {
            memory = transientBytes(stats);
        }
        if (i == 59 || i == 119) {
            CHECK(transientBytes(stats) == memory);
        }
    }
    const renderer::FrameReadback last = value(f.renderer->readback(), "readback");
    CHECK(widths.front() == 96);
    CHECK(widths[59] == 64);
    CHECK(widths.back() == 96);
    std::optional<std::size_t> lastChange;
    for (std::size_t i = 1; i < widths.size(); ++i) {
        if (widths[i] != widths[i - 1]) {
            CAPTURE(i);
            CHECK((!lastChange || i - *lastChange >= 4));
            lastChange = i;
        }
    }
    const float expected = kAlbedo * kIlluminance / std::numbers::pi_v<float>;
    for (const auto& [x, y] : {std::pair{64U, 64U}, std::pair{10U, 10U}, std::pair{120U, 80U}}) {
        CAPTURE(x);
        CAPTURE(y);
        for (const float c : radianceAt(last, x, y)) {
            CHECK(c == doctest::Approx(expected).epsilon(0.02));
        }
    }
}

} // namespace kagami::test

// SPDX-License-Identifier: Apache-2.0
// Renderer failure paths (#96 A13): every persistent resource set is allocated all or nothing,
// a failed allocation leaves nothing live, and a retry at the same or the previous extent
// allocates again instead of importing stale handles. An accumulation mode switch fits in the
// larger mode's budget (#119), and a failed frame commits no frame state (#96 A09, A30).
// Meshes and images can be removed, built or still pending (Phase 7b B0).

#include "renderer_fixtures.hpp"
#include "renderer_test_access.hpp"

#include <kagami/shader_lib/passes.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr platform::Extent kExtent{.width = 64, .height = 64};

[[nodiscard]] std::uint64_t used(const rhi::Device& device, rhi::MemoryCategory category) {
    return device.memoryStats().categories.at(static_cast<std::size_t>(category)).used;
}

/// Renders one frame that must fail with OutOfMemory, then returns the category's usage once
/// the device has retired everything the failed frame released.
[[nodiscard]] std::uint64_t failFrame(rhi::Device& device, renderer::Renderer& r,
                                      const renderer::FrameDesc& frame,
                                      const renderer::FrameTarget& target,
                                      rhi::MemoryCategory category) {
    unwrap(device.beginFrame(), "begin constrained frame");
    const auto result = r.renderFrame(frame, target);
    REQUIRE_FALSE(result.has_value());
    REQUIRE((result.error().code == ErrorCode::OutOfMemory));
    unwrap(device.waitIdle(), "retire the failed frame's allocations");
    return used(device, category);
}

/// The TransientTargets bytes that survive a resize: everything but the graph blocks and the
/// histories of the target's extent, which a resize releases before it allocates (#278). Measured
/// on an idle renderer that has not rendered yet, by failing a frame at `extent`, whose first
/// history must need more than 4 MiB.
[[nodiscard]] std::uint64_t persistentBytes(const RendererFixture& f,
                                            const renderer::FrameDesc& frame,
                                            platform::Extent extent, std::uint64_t budget) {
    constexpr auto kCategory = rhi::MemoryCategory::TransientTargets;
    constexpr std::uint64_t kCache =
        (std::uint64_t{gpu::kCacheSlots} * (sizeof(gpu::CacheSlot) + sizeof(gpu::CacheStaging))) +
        (std::uint64_t{gpu::kLightMixCells} * sizeof(std::uint32_t)) +
        (std::uint64_t{gpu::kFogRequests} * sizeof(gpu::FogRequest));
    constexpr std::uint64_t kMargin = 4U << 20U;
    const auto before = used(*f.device, kCategory);
    const auto pressure = value(f.device->createBuffer({.size = budget - before - kCache - kMargin,
                                                        .usage = rhi::BufferUsage::Storage,
                                                        .category = kCategory}),
                                "leave room for the radiance cache only");
    const auto pressureBytes = used(*f.device, kCategory) - before;
    const auto failed = failFrame(*f.device, *f.renderer, frame,
                                  {.extent = extent, .readbacks = Readback::Display}, kCategory);
    f.device->destroyBuffer(pressure);
    unwrap(f.device->waitIdle(), "release the probe's pressure");
    return failed - pressureBytes;
}

/// The error code of a call that must fail.
[[nodiscard]] ErrorCode failure(const Result<void>& result) {
    REQUIRE_FALSE(result.has_value());
    return result.error().code;
}

} // namespace

TEST_CASE("A13: radiance cache creation retries after the staging allocation fails" *
          doctest::test_suite("gpu-smoke")) {
    constexpr auto kCategory = rhi::MemoryCategory::TransientTargets;
    constexpr std::uint64_t kCacheTable =
        (std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheSlot)) +
        (std::uint64_t{gpu::kLightMixCells} * sizeof(std::uint32_t)) +
        (std::uint64_t{gpu::kFogRequests} * sizeof(gpu::FogRequest));
    constexpr std::uint64_t kCacheStaging =
        std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheStaging);
    constexpr std::uint64_t kMargin = 16U << 20U; // The targets of a 64x64 frame fit in it.
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(static_cast<std::size_t>(kCategory)) = kCacheTable + kCacheStaging + kMargin;
    auto device = createDevice({.memoryBudgets = budgets});
    auto renderer =
        value(renderer::Renderer::create(*device, {.shaderDirectory = KAGAMI_SHADER_DIR}),
              "create renderer");
    const auto pressure =
        value(device->createBuffer(
                  {.size = kMargin * 2, .usage = rhi::BufferUsage::Storage, .category = kCategory}),
              "reserve transient budget");
    const auto baseline = used(*device, kCategory);

    const auto camera = cameraAt({0.0, 0.0, 2.0});
    const renderer::FrameDesc frame{.camera = camera, .previousCamera = camera};
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Display};
    for (std::uint32_t attempt = 0; attempt < 2; ++attempt) {
        CAPTURE(attempt);
        CHECK(failFrame(*device, *renderer, frame, target, kCategory) == baseline);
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

TEST_CASE("A13: accumulation retries after the second history texture fails" *
          doctest::test_suite("gpu-smoke")) {
    // A Mean resize retires the old targets, drains, allocates the new reservoirs and then the
    // history pair. The budget leaves room for one history texture.
    // (A mode switch cannot trigger this any more: since #119 a Mean frame first releases the
    // denoiser set, which frees more than the pair needs.)
    constexpr auto kCategory = rhi::MemoryCategory::TransientTargets;
    constexpr std::uint64_t kBudget = 192U << 20U;
    constexpr platform::Extent kResized{.width = 512, .height = 512};
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(static_cast<std::size_t>(kCategory)) = kBudget;
    const RendererFixture f({.memoryBudgets = budgets});
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    const renderer::FrameDesc frame{
        .camera = camera, .previousCamera = camera, .accumulation = renderer::Accumulation::Mean};
    const auto persistent = persistentBytes(f, frame, kResized, kBudget);
    (void)f.render(frame, {.extent = kExtent, .readbacks = Readback::Display},
                   rhi::kFramesInFlight);
    unwrap(f.device->waitIdle(), "finish the mean frames");

    // Measured on this device, so the allocator's sizes and alignment are the renderer's.
    const auto bytesOf = [&](platform::Extent extent, bool reservoirs) {
        const auto before = used(*f.device, kCategory);
        const std::uint64_t pixels = std::uint64_t{extent.width} * extent.height;
        std::vector<rhi::BufferHandle> buffers;
        std::vector<rhi::TextureHandle> textures;
        for (std::uint32_t i = 0; i < 2; ++i) {
            if (reservoirs) {
                buffers.push_back(
                    value(f.device->createBuffer({.size = pixels * sizeof(gpu::DiHistory),
                                                  .usage = rhi::BufferUsage::Storage,
                                                  .category = kCategory}),
                          "probe a reservoir buffer"));
            } else {
                textures.push_back(
                    value(f.device->createTexture({.width = extent.width,
                                                   .height = extent.height,
                                                   .format = rhi::Format::Rgba32Float,
                                                   .usage = rhi::TextureUsage::Storage,
                                                   .category = kCategory}),
                          "probe an accumulation texture"));
            }
        }
        const auto bytes = used(*f.device, kCategory) - before;
        for (const auto b : buffers) {
            f.device->destroyBuffer(b);
        }
        for (const auto t : textures) {
            f.device->destroyTexture(t);
        }
        unwrap(f.device->waitIdle(), "retire the probes");
        return bytes;
    };
    const auto reservoirs = bytesOf(kResized, true);
    const auto textureBytes = bytesOf(kResized, false) / 2;
    // Free after the drain and the new reservoirs: one and a half history textures.
    const auto baseline = used(*f.device, kCategory);
    const auto free = reservoirs + textureBytes + (textureBytes / 2);
    REQUIRE(persistent + free > baseline);
    REQUIRE(kBudget > persistent + free);
    const auto pressure = value(f.device->createBuffer({.size = kBudget - persistent - free,
                                                        .usage = rhi::BufferUsage::Storage,
                                                        .category = kCategory}),
                                "leave room for only one accumulation texture");
    const auto pressureBytes = used(*f.device, kCategory) - baseline;

    const renderer::FrameTarget resized{.extent = kResized, .readbacks = Readback::Display};
    const auto failed = failFrame(*f.device, *f.renderer, frame, resized, kCategory);
    // The old targets are gone and the new reservoirs stay; the partial pair does not.
    CHECK(failed == persistent + pressureBytes + reservoirs);
    CHECK(failFrame(*f.device, *f.renderer, frame, resized, kCategory) == failed);

    f.device->destroyBuffer(pressure);
    unwrap(f.device->waitIdle(), "release transient budget");
    CHECK(f.render(frame, resized).display.size() == std::size_t{kResized.width} * kResized.height);
}

TEST_CASE("A13: history sets roll back a partial allocation and retry" *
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
    const bool resize = group == Group::Taau || group == Group::Reservoirs;
    constexpr std::uint64_t kBudget = 768U << 20U;
    const auto category =
        fog ? rhi::MemoryCategory::Textures : rhi::MemoryCategory::TransientTargets;
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(static_cast<std::size_t>(category)) = kBudget;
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
    const auto initialFrame = frame;
    constexpr platform::Extent kLarge{.width = 1024, .height = 1024};
    const auto persistent = resize ? persistentBytes(f, frame, kLarge, kBudget) : 0;
    // Every frame slot holds its graph block and readback buffer before the budget is pinned.
    (void)f.render(frame, kInitial, rhi::kFramesInFlight);
    unwrap(f.device->waitIdle(), "finish warmup");

    const auto baseline = used(*f.device, category);
    std::uint64_t firstBytes = 0;
    if (group == Group::Reservoirs) {
        const auto probe =
            value(f.device->createBuffer(
                      {.size = std::uint64_t{kLarge.width} * kLarge.height * sizeof(gpu::DiHistory),
                       .usage = rhi::BufferUsage::Storage,
                       .category = category}),
                  "measure a DI replacement");
        firstBytes = used(*f.device, category) - baseline;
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
        firstBytes = used(*f.device, category) - baseline;
        f.device->destroyTexture(probe);
    }
    unwrap(f.device->waitIdle(), "retire the probe");
    const std::uint64_t fit = fog ? 2U : 1U;
    const auto headroom = (fit * firstBytes) + (firstBytes / 2);
    // What the failing frame allocates next to.
    const auto kept = resize ? persistent : baseline;
    REQUIRE(kept + headroom >= baseline);
    REQUIRE(kBudget > kept + headroom);
    const auto pressure = value(f.device->createBuffer({.size = kBudget - kept - headroom,
                                                        .usage = rhi::BufferUsage::Storage,
                                                        .category = category}),
                                "leave budget for only part of the set");
    const auto constrained = used(*f.device, category);
    const auto free = kBudget - kept - (constrained - baseline);
    REQUIRE(free >= fit * firstBytes);
    REQUIRE(free < (fit + 1) * firstBytes);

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
    // A resize retires the old set before it allocates (no two full sets in the budget), so a
    // failure may leave less than `constrained` live, never more, and a retry never grows it.
    const auto failed = failFrame(*f.device, *f.renderer, frame, target, category);
    CHECK(failed <= constrained);
    CHECK(failFrame(*f.device, *f.renderer, frame, target, category) == failed);

    // Back at the previous extent, the retired set must be allocated again rather than pass the
    // extent check with stale handles.
    if (resize) {
        CHECK(f.render(initialFrame, kInitial).display.size() ==
              std::size_t{kExtent.width} * kExtent.height);
    }

    f.device->destroyBuffer(pressure);
    unwrap(f.device->waitIdle(), "release budget pressure");
    CHECK(f.render(frame, target).display.size() ==
          std::size_t{target.extent.width} * target.extent.height);
}

TEST_CASE("A13: atmosphere LUTs roll back a partial allocation and retry" *
          doctest::test_suite("gpu-smoke")) {
    constexpr auto kCategory = rhi::MemoryCategory::Textures;
    constexpr std::uint64_t kBudget = 64U << 20U;
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(static_cast<std::size_t>(kCategory)) = kBudget;
    const RendererFixture f({.memoryBudgets = budgets});
    const auto camera = cameraAt({0.0, 1.0, 0.0});
    renderer::FrameDesc frame{.camera = camera, .previousCamera = camera};
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Display};
    (void)f.render(frame, target);
    unwrap(f.device->waitIdle(), "finish uniform-environment frame");

    // Leave room for the transmittance LUT (the first one created) but not the whole set.
    const auto baseline = used(*f.device, kCategory);
    const auto probe = value(
        f.device->createTexture({.width = gpu::kSkyTransmittanceWidth,
                                 .height = gpu::kSkyTransmittanceHeight,
                                 .format = rhi::Format::Rgba16Float,
                                 .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Storage,
                                 .category = kCategory}),
        "measure the transmittance LUT");
    const auto lutBytes = used(*f.device, kCategory) - baseline;
    f.device->destroyTexture(probe);
    unwrap(f.device->waitIdle(), "retire the probe");
    const auto headroom = lutBytes + (lutBytes / 2);
    REQUIRE(kBudget > baseline + headroom);
    const auto pressure = value(f.device->createBuffer({.size = kBudget - baseline - headroom,
                                                        .usage = rhi::BufferUsage::Storage,
                                                        .category = kCategory}),
                                "leave budget for part of the atmosphere");
    const auto constrained = used(*f.device, kCategory);

    frame.environment = {.mode = renderer::EnvironmentMode::Atmosphere};
    for (std::uint32_t attempt = 0; attempt < 2; ++attempt) {
        CAPTURE(attempt);
        CHECK(failFrame(*f.device, *f.renderer, frame, target, kCategory) == constrained);
    }

    f.device->destroyBuffer(pressure);
    unwrap(f.device->waitIdle(), "release budget pressure");
    CHECK(f.render(frame, target).display.size() == std::size_t{kExtent.width} * kExtent.height);
}

TEST_CASE("A30: a failed frame does not commit its sky inputs" * doctest::test_suite("gpu-smoke")) {
    // A frame that fails after prepareSky must leave the sky view dirty: the retry with the
    // same sun rewrites it instead of shading with the previous sun's view.
    constexpr auto kCategory = rhi::MemoryCategory::TransientTargets;
    constexpr std::uint64_t kBudget = 96U << 20U;
    constexpr std::uint64_t kHeadroom = 1U << 20U;
    constexpr platform::Extent kLarge{.width = 512, .height = 512};
    const auto sun = [](Quat rotation) {
        return renderer::LightDesc{.type = renderer::LightType::Directional,
                                   .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, rotation),
                                   .intensity = 100000.0F,
                                   .angularRadius = 0.004654F,
                                   .sun = true};
    };
    const std::array sunA{sun(quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F))};
    const std::array sunB{sun(quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 1.5F) *
                              quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -1.0F))};
    const auto camera = cameraAt({0.0, 1.0, 0.0});
    const auto frameWith = [&](std::span<const renderer::LightDesc> lights) {
        return renderer::FrameDesc{.camera = camera,
                                   .previousCamera = camera,
                                   .lights = lights,
                                   .environment = {.mode = renderer::EnvironmentMode::Atmosphere}};
    };
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Radiance};
    const auto meanRadiance = [](const renderer::FrameReadback& r) {
        std::array<double, 3> sum{};
        for (std::size_t p = 0; p < r.radiance.size() / 4; ++p) {
            for (std::size_t c = 0; c < 3; ++c) {
                sum.at(c) += r.radiance[(p * 4) + c];
            }
        }
        return sum;
    };
    std::array<double, 3> expected{};
    {
        const RendererFixture fresh;
        expected = meanRadiance(fresh.render(frameWith(sunB), target));
    }

    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(static_cast<std::size_t>(kCategory)) = kBudget;
    const RendererFixture f({.memoryBudgets = budgets});
    (void)f.render(frameWith(sunA), target, rhi::kFramesInFlight);
    unwrap(f.device->waitIdle(), "finish the first sun's frames");
    const auto baseline = used(*f.device, kCategory);
    REQUIRE(kBudget > baseline + kHeadroom);
    const auto pressure = value(f.device->createBuffer({.size = kBudget - baseline - kHeadroom,
                                                        .usage = rhi::BufferUsage::Storage,
                                                        .category = kCategory}),
                                "leave no room for a larger frame");
    (void)failFrame(*f.device, *f.renderer, frameWith(sunB),
                    {.extent = kLarge, .readbacks = Readback::Radiance}, kCategory);
    f.device->destroyBuffer(pressure);
    unwrap(f.device->waitIdle(), "release budget pressure");

    const auto rendered = meanRadiance(f.render(frameWith(sunB), target));
    for (std::size_t c = 0; c < 3; ++c) {
        CAPTURE(c);
        CHECK(rendered.at(c) == doctest::Approx(expected.at(c)).epsilon(1e-3));
    }
}

TEST_CASE("#119: an accumulation mode switch needs only the new mode's targets" *
          doctest::test_suite("gpu-smoke")) {
    // Each mode's steady TransientTargets use, measured alone on its own device, bounds the
    // budget of a device that switches between them: the switch must release the previous
    // mode's histories and graph blocks before it allocates the new ones.
    constexpr auto kCategory = rhi::MemoryCategory::TransientTargets;
    constexpr platform::Extent kSwitchExtent{.width = 256, .height = 256};
    using renderer::Accumulation;
    constexpr std::array kModes{Accumulation::Converge, Accumulation::Temporal, Accumulation::Mean,
                                Accumulation::Temporal, Accumulation::Converge};
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    const auto frameIn = [&](Accumulation mode) {
        return renderer::FrameDesc{
            .camera = camera, .previousCamera = camera, .accumulation = mode};
    };
    const renderer::FrameTarget target{.extent = kSwitchExtent, .readbacks = Readback::Display};
    std::uint64_t budget = 0;
    for (const Accumulation mode :
         {Accumulation::Converge, Accumulation::Temporal, Accumulation::Mean}) {
        const RendererFixture f;
        (void)f.render(frameIn(mode), target, rhi::kFramesInFlight + 1);
        unwrap(f.device->waitIdle(), "finish the single-mode frames");
        budget = std::max(budget, used(*f.device, kCategory));
    }
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(static_cast<std::size_t>(kCategory)) = budget;
    const RendererFixture f({.memoryBudgets = budgets});
    for (const Accumulation mode : kModes) {
        CAPTURE(static_cast<int>(mode));
        CHECK(f.render(frameIn(mode), target, rhi::kFramesInFlight + 1).display.size() ==
              std::size_t{kSwitchExtent.width} * kSwitchExtent.height);
    }
}

TEST_CASE("A09: meshes added before a failed frame are built by its retry" *
          doctest::test_suite("gpu-smoke")) {
    // The BLAS still to build are the meshOrder suffix past the last submitted frame: a frame
    // that fails after declaring the builds must leave them pending for the next one.
    constexpr auto kCategory = rhi::MemoryCategory::TransientTargets;
    constexpr std::uint64_t kBudget = 96U << 20U;
    constexpr std::uint64_t kHeadroom = 1U << 20U;
    constexpr platform::Extent kLarge{.width = 512, .height = 512};
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(static_cast<std::size_t>(kCategory)) = kBudget;
    const RendererFixture f({.memoryBudgets = budgets});
    const renderer::MaterialId white = f.addMaterial({.metallic = 0.0F});
    std::vector<renderer::InstanceDesc> instances;
    const auto add = [&](double x) {
        const renderer::Placement place = placeAt({x, 0.0, 0.0}, {0.6F, 0.6F, 1.0F});
        instances.push_back({.mesh = f.addMesh(makeQuad()),
                             .material = white,
                             .current = place,
                             .previous = place});
    };
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    const auto frame = [&] {
        return renderer::FrameDesc{
            .camera = camera, .previousCamera = camera, .instances = instances};
    };
    // Pixel columns of quads at x = -0.6, 0 and +0.6 at y = 32 (half-width 1.09 m at 2 m).
    constexpr std::array<std::uint32_t, 3> kColumns{14, 32, 50};
    const auto visible = [&](const renderer::FrameReadback& r) {
        std::vector<std::uint32_t> ids;
        ids.reserve(instances.size());
        for (std::size_t i = 0; i < instances.size(); ++i) {
            ids.push_back(r.visibility[((std::size_t{32} * r.width) + kColumns.at(i)) * 2]);
        }
        return ids;
    };
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Visibility};

    add(-0.6);
    (void)f.render(frame(), target, rhi::kFramesInFlight);
    unwrap(f.device->waitIdle(), "finish the first mesh's frames");
    add(0.0);
    const auto baseline = used(*f.device, kCategory);
    REQUIRE(kBudget > baseline + kHeadroom);
    const auto pressure = value(f.device->createBuffer({.size = kBudget - baseline - kHeadroom,
                                                        .usage = rhi::BufferUsage::Storage,
                                                        .category = kCategory}),
                                "leave no room for a larger frame");
    (void)failFrame(*f.device, *f.renderer, frame(), {.extent = kLarge}, kCategory);
    f.device->destroyBuffer(pressure);
    unwrap(f.device->waitIdle(), "release budget pressure");
    CHECK(visible(f.render(frame(), target)) == std::vector<std::uint32_t>{0, 1});

    // An incremental upload after the retry builds only the new mesh.
    add(0.6);
    CHECK(visible(f.render(frame(), target)) == std::vector<std::uint32_t>{0, 1, 2});
}

TEST_CASE("B0: removed meshes leave holes the scene upload keeps by handle index" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const renderer::MaterialId white = f.addMaterial({.metallic = 0.0F});
    MeshBuffers small = makeQuad();
    for (gpu::MeshVertex& v : small.vertices) {
        v.position = {v.position.x * 0.25F, v.position.y * 0.25F, 0.0F};
    }
    const auto instance = [&](renderer::MeshId mesh, double x) {
        const renderer::Placement place = placeAt({x, 0.0, 0.0}, {0.6F, 0.6F, 1.0F});
        return renderer::InstanceDesc{
            .mesh = mesh, .material = white, .current = place, .previous = place};
    };
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Visibility};
    // Pixel columns at y = 32: quad centers at x = -0.6, 0 and +0.6 (half-width 1.09 m at 2 m),
    // and 5 px right of the center ones, inside a full quad (8.8 px half-width) but outside a
    // quarter-size one (2.2 px).
    const auto visible = [&](std::span<const renderer::InstanceDesc> instances) {
        const auto r =
            f.render({.camera = camera, .previousCamera = camera, .instances = instances}, target);
        std::vector<std::uint32_t> ids;
        for (const std::uint32_t x : {14U, 32U, 37U, 50U, 55U}) {
            ids.push_back(r.visibility[((std::size_t{32} * r.width) + x) * 2]);
        }
        return ids;
    };
    constexpr std::uint32_t kNone = gpu::kInvalidInstance;

    const renderer::MeshId a = f.addMesh(makeQuad());
    const renderer::MeshId b = f.addMesh(makeQuad());
    const renderer::MeshId c = f.addMesh(small);
    const std::array first{instance(a, -0.6), instance(b, 0.0), instance(c, 0.6)};
    CHECK(visible(first) == std::vector<std::uint32_t>{0, 1, 1, 2, kNone});

    // Remove a built mesh, then add and remove one whose upload and BLAS build are pending.
    unwrap(f.renderer->removeMesh(b), "remove a built mesh");
    unwrap(f.renderer->removeMesh(f.addMesh(makeQuad())), "remove a pending mesh");
    CHECK((failure(f.renderer->removeMesh(b)) == ErrorCode::NotFound));
    // `d` takes a freed index while `c` keeps its own: with records packed in insertion order,
    // `c` would draw `d`'s full quad and `d` would draw `c`'s small one.
    const renderer::MeshId d = f.addMesh(makeQuad());
    const std::array second{instance(a, -0.6), instance(c, 0.6), instance(d, 0.0)};
    CHECK(visible(second) == std::vector<std::uint32_t>{0, 2, 2, 1, kNone});

    const std::array stale{instance(b, 0.0)};
    unwrap(f.device->beginFrame(), "begin a frame naming a removed mesh");
    const auto failed = f.renderer->renderFrame(
        {.camera = camera, .previousCamera = camera, .instances = stale}, target);
    CHECK((failure(failed) == ErrorCode::InvalidArgument));
}

TEST_CASE("B0: an image is removable once no material samples it" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const std::vector<std::byte> texel{std::byte{255}, std::byte{255}, std::byte{255},
                                       std::byte{255}};
    const std::vector<std::vector<std::byte>> mips{texel};
    const auto addImage = [&] {
        return value(f.renderer->addImage(
                         {.width = 1, .height = 1, .format = rhi::Format::Rgba8Srgb, .mips = mips}),
                     "addImage");
    };
    const renderer::ImageId image = addImage();
    const renderer::MaterialId material = f.addMaterial({.baseColor = image});
    CHECK((failure(f.renderer->removeImage(image)) == ErrorCode::InvalidArgument));
    unwrap(f.renderer->updateMaterial(material, {}), "drop the image from the material");
    unwrap(f.renderer->removeImage(image), "remove an image no material samples");
    CHECK((failure(f.renderer->removeImage(image)) == ErrorCode::NotFound));

    // An image removed before its upload ran drops the upload; the next frame still renders.
    unwrap(f.renderer->removeImage(addImage()), "remove a pending image");
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    (void)f.render({.camera = camera, .previousCamera = camera},
                   {.extent = kExtent, .readbacks = Readback::Display});
}

TEST_CASE("#237: a bulk load larger than the staging budget flushes its uploads" *
          doctest::test_suite("gpu-smoke")) {
    // Four 1 MiB images under a budget that holds two pending uploads: the third add flushes
    // the queued copies (mesh `a` among them, whose BLAS build waits for the next frame).
    constexpr auto kCategory = rhi::MemoryCategory::Staging;
    constexpr std::uint32_t kSize = 512;
    constexpr std::uint64_t kImageBytes = std::uint64_t{kSize} * kSize * 4;
    std::uint64_t baseline = 0;
    {
        const RendererFixture probe;
        const auto camera = cameraAt({0.0, 0.0, 2.0});
        (void)probe.render({.camera = camera, .previousCamera = camera},
                           {.extent = kExtent, .readbacks = Readback::Radiance});
        unwrap(probe.device->waitIdle(), "retire the probe frame");
        baseline = used(*probe.device, kCategory);
    }
    auto budgets = rhi::kDefaultMemoryBudgets;
    budgets.at(static_cast<std::size_t>(kCategory)) = baseline + (kImageBytes * 5 / 2);
    const RendererFixture f({.memoryBudgets = budgets});

    const auto solid = [&](std::byte r, std::byte g) {
        std::vector<std::byte> texels(kImageBytes);
        for (std::size_t i = 0; i < texels.size(); i += 4) {
            texels[i] = r;
            texels[i + 1] = g;
            texels[i + 2] = std::byte{0};
            texels[i + 3] = std::byte{255};
        }
        const std::vector<std::vector<std::byte>> mips{std::move(texels)};
        return value(
            f.renderer->addImage(
                {.width = kSize, .height = kSize, .format = rhi::Format::Rgba8Srgb, .mips = mips}),
            "addImage");
    };
    const renderer::MeshId a = f.addMesh(makeQuad());
    const renderer::ImageId red = solid(std::byte{255}, std::byte{0});
    (void)solid(std::byte{0}, std::byte{0});
    const renderer::ImageId green = solid(std::byte{0}, std::byte{255}); // flushes a, red
    (void)solid(std::byte{0}, std::byte{0});                             // flushes green
    const renderer::MeshId b = f.addMesh(makeQuad());

    const auto instance = [&](renderer::MeshId mesh, renderer::ImageId image, double x) {
        const renderer::Placement place = placeAt({x, 0.0, 0.0}, {0.8F, 0.8F, 1.0F});
        return renderer::InstanceDesc{.mesh = mesh,
                                      .material = f.addMaterial({.baseColor = image}),
                                      .current = place,
                                      .previous = place};
    };
    const std::array instances{instance(a, red, -0.6), instance(b, green, 0.6)};
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    const auto r =
        f.render({.camera = camera,
                  .previousCamera = camera,
                  .instances = instances,
                  .environment = {.radiance = {1.0F, 1.0F, 1.0F}}},
                 {.extent = kExtent, .readbacks = Readback::Radiance | Readback::Visibility});
    CHECK(used(*f.device, kCategory) <= budgets.at(static_cast<std::size_t>(kCategory)));
    // Quad centers at x = -0.6 and +0.6 m are pixel columns 14 and 50 of row 32.
    const auto pixel = [&](std::uint32_t x) { return (std::size_t{32} * r.width) + x; };
    CHECK(r.visibility[pixel(14) * 2] == 0);
    CHECK(r.visibility[pixel(50) * 2] == 1);
    CHECK(r.radiance[(pixel(14) * 4) + 0] > 4.0F * r.radiance[(pixel(14) * 4) + 1]);
    CHECK(r.radiance[(pixel(50) * 4) + 1] > 4.0F * r.radiance[(pixel(50) * 4) + 0]);
}

TEST_CASE("Both frame slots take a rebuilt emitter table" * doctest::test_suite("gpu-smoke")) {
    // Each frame slot keeps its own copy of the emitter table and rewrites it only when it holds
    // an older rebuild. Moving the emission from the left panel to the right one rebuilds the
    // table; a slot that kept the old copy would aim next-event estimation at the dark panel.
    const RendererFixture f;
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const renderer::MaterialId lit = f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                                                    .emissive = {50.0F, 50.0F, 50.0F},
                                                    .metallic = 0.0F,
                                                    .specular = 0.0F});
    const renderer::MaterialId dark = f.addMaterial(
        {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
    const renderer::MeshId plane = f.addMesh(makeQuad(6.0F), {}, false);
    CHECK(renderer::RendererTestAccess::emitterGeometryBytes(*f.renderer, plane) == 0);
    const renderer::MeshId quad = f.addMesh(makeQuad());
    CHECK(renderer::RendererTestAccess::emitterGeometryBytes(*f.renderer, quad) > 0);
    const renderer::Placement floor = placeAt({});
    const auto panel = [&](double x, renderer::MaterialId material) {
        const renderer::Placement at =
            placeAt({x, 0.0, 1.0}, {0.5F, 0.5F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, kPi));
        return renderer::InstanceDesc{
            .mesh = quad, .material = material, .current = at, .previous = at};
    };
    const auto camera = cameraAt({0.0, 0.0, 3.0});
    // Mean irradiance of the left and right halves of the floor, one sample per pixel.
    const auto halves = [&](renderer::MaterialId left, renderer::MaterialId right) {
        const std::array instances{
            renderer::InstanceDesc{
                .mesh = plane, .material = gray, .current = floor, .previous = floor},
            panel(-1.0, left), panel(1.0, right)};
        const auto r = f.render({.camera = camera,
                                 .previousCamera = camera,
                                 .instances = instances,
                                 .accumulation = renderer::Accumulation::Mean},
                                {.extent = kExtent, .readbacks = Readback::Radiance});
        std::array<double, 2> sum{};
        for (std::uint32_t y = 16; y < 48; ++y) {
            for (std::uint32_t x = 4; x < 60; ++x) {
                if (x >= 28 && x < 36) {
                    continue;
                }
                sum.at(x < 32 ? 0 : 1) += r.radiance[((std::size_t{y} * r.width) + x) * 4];
            }
        }
        return sum;
    };
    static_cast<void>(halves(dark, dark));
    CHECK(renderer::RendererTestAccess::emitterGeometryBytes(*f.renderer, quad) > 0);
    for (std::uint32_t i = 0; i < rhi::kFramesInFlight; ++i) {
        const auto before = halves(lit, dark);
        CHECK(before[0] > 4.0 * before[1]);
        CHECK(renderer::RendererTestAccess::emitterGeometryBytes(*f.renderer, quad) == 0);
    }
    std::array<std::array<double, 2>, rhi::kFramesInFlight> after{};
    for (auto& slot : after) {
        slot = halves(dark, lit);
        CHECK(slot[1] > 4.0 * slot[0]);
    }
    CHECK(after[0][1] == doctest::Approx(after[1][1]).epsilon(0.2));
}

TEST_CASE("#359: only a changed area or index rebuilds the emitter table of the same emitters") {
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId dark = f.addMaterial({});
    const renderer::MaterialId lit = f.addMaterial({.emissive = {5.0F, 5.0F, 5.0F}});
    const auto camera = cameraAt({0.0, 0.0, 3.0});
    struct Table {
        std::uint64_t key = 0;
        std::uint64_t rebuilds = 0;
    };
    // The table after a frame with `darkBefore` dark quads ahead of the emissive one.
    const auto tableOf = [&](std::size_t darkBefore, float angle, float scale) {
        const renderer::Placement at =
            placeAt({}, {scale, 1.0F, 1.0F}, quatFromAxisAngle({0.0F, 1.0F, 0.0F}, angle));
        std::vector<renderer::InstanceDesc> instances(
            darkBefore + 1,
            renderer::InstanceDesc{.mesh = quad, .material = dark, .current = at, .previous = at});
        instances.back().material = lit;
        static_cast<void>(
            f.render({.camera = camera, .previousCamera = camera, .instances = instances},
                     {.extent = kExtent, .readbacks = Readback::Radiance}));
        return Table{.key = renderer::RendererTestAccess::emitterKey(*f.renderer),
                     .rebuilds = renderer::RendererTestAccess::emitterRebuilds(*f.renderer)};
    };
    const Table first = tableOf(1, 0.0F, 1.0F);
    Table last = first;
    for (const float angle : {0.1F, 0.7F, 2.0F}) {
        last = tableOf(1, angle, 1.0F);
        CHECK(last.rebuilds == first.rebuilds);
    }
    last = tableOf(2, 2.0F, 1.0F); // The emitter's instance index moves.
    CHECK(last.rebuilds == first.rebuilds + 1);
    last = tableOf(2, 2.0F, 1.5F);
    CHECK(last.rebuilds == first.rebuilds + 2);
    CHECK(last.key == first.key);
}

TEST_CASE("#231: TLAS growth on every frame fits the acceleration-structure slots" *
          doctest::test_suite("gpu-smoke")) {
    // The slot array is as small as the lowest driver limit, and a replaced TLAS holds its slot
    // until the GPU has finished with it. Doubling the instance count each frame, without waiting
    // in between, replaces both structures of a frame slot as often as growth can.
    constexpr std::size_t kMaxInstances = 16384;
    const RendererFixture f;
    const renderer::Placement at = placeAt({});
    const std::vector<renderer::InstanceDesc> instances(
        kMaxInstances, renderer::InstanceDesc{.mesh = f.addMesh(makeQuad()),
                                              .material = f.addMaterial({}),
                                              .current = at,
                                              .previous = at});
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    for (std::size_t count = 1; count <= kMaxInstances; count *= 2) {
        CAPTURE(count);
        unwrap(f.device->beginFrame(), "beginFrame");
        unwrap(f.renderer->renderFrame({.camera = camera,
                                        .previousCamera = camera,
                                        .instances = std::span(instances).first(count)},
                                       {.extent = kExtent}),
               "renderFrame");
    }
    unwrap(f.device->waitIdle(), "finish the growth frames");
    requireCleanValidation(*f.device);
}

} // namespace kagami::test

// SPDX-License-Identifier: Apache-2.0
// Phase 7b streaming gates on the cooked Stress-7b scene (docs/geometry.md §9): G-evict walks the
// scene with streamed textures and mesh pages in small Textures and Geometry budgets; G-io
// compares the CPU frame time of the walk with streaming on against a preloaded scene.

#include "ldr_flip_rgba.hpp"
#include "stress7b_fixture.hpp"
#include "temporal_gate.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;

[[nodiscard]] runtime::Registry loadStreamed(renderer::Renderer& renderer,
                                             runtime::AssetLibrary& assets) {
    assets = value(runtime::AssetLibrary::open(KAGAMI_STRESS7B_ASSET_DIR), "AssetLibrary::open");
    unwrap(assets.enableStreaming(), "enableStreaming");
    const runtime::cooked::ManifestEntry* entry = assets.manifest().findByName("stress7b");
    REQUIRE(entry != nullptr);
    return value(assets.loadScene(renderer, entry->guid), "loadScene");
}

[[nodiscard]] std::uint64_t used(const rhi::Device& device, rhi::MemoryCategory category) {
    return device.memoryStats().categories.at(static_cast<std::size_t>(category)).used;
}

/// Streaming of one memory category over a walk.
struct CategoryRun {
    std::uint64_t peak = 0; ///< Largest usage of the category seen.
    std::uint64_t uploaded = 0;
    std::uint32_t evicted = 0;
    std::uint32_t failed = 0;
    std::uint32_t maxMissing = 0;

    void add(const renderer::GpuStats::Residency& stats, std::uint64_t usage) {
        peak = std::max(peak, usage);
        uploaded += stats.uploadedBytes;
        evicted += stats.evicted;
        failed += stats.failedAllocations;
        maxMissing = std::max(maxMissing, stats.missing);
    }
};

struct WalkRun {
    std::vector<double> cpuMs;                       ///< build + renderFrame + stream per frame.
    std::vector<std::vector<std::uint8_t>> displays; ///< Every kSampleEvery frames.
    CategoryRun textures;
    CategoryRun geometry;
};

constexpr std::size_t kSampleEvery = 250;

/// Walks `cameras` from a history reset, streaming after every frame.
[[nodiscard]] WalkRun walk(SceneFixture& f, std::span<const renderer::CameraDesc> cameras) {
    WalkRun run;
    for (std::size_t i = 0; i < cameras.size(); ++i) {
        unwrap(f.device->beginFrame(), "beginFrame");
        const auto start = std::chrono::steady_clock::now();
        renderer::FrameDesc frame = value(f.builder.build(f.world, f.assets, *f.renderer), "build");
        frame.camera = cameras[i];
        frame.previousCamera = cameras[i == 0 ? 0 : i - 1];
        frame.frameIndex = static_cast<std::uint32_t>(i);
        frame.resetHistory = i == 0;
        const bool sampled = (i + 1) % kSampleEvery == 0;
        unwrap(f.renderer->renderFrame(frame,
                                       {.extent = kStressExtent,
                                        .readbacks = sampled ? Readback::Display : Readback::None}),
               "renderFrame");
        unwrap(f.assets.stream(*f.renderer), "stream");
        run.cpuMs.push_back(
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count());
        if (sampled) {
            run.displays.push_back(displayBytes(value(f.renderer->readback(), "readback")));
        }
        const renderer::GpuStats stats = f.renderer->stats();
        run.textures.add(stats.textures, used(*f.device, rhi::MemoryCategory::Textures));
        run.geometry.add(stats.geometry, used(*f.device, rhi::MemoryCategory::Geometry));
    }
    return run;
}

[[nodiscard]] double percentile(std::vector<double> values, double p) {
    std::ranges::sort(values);
    const auto index = static_cast<std::size_t>(p * static_cast<double>(values.size() - 1));
    return values.at(index);
}

} // namespace

TEST_CASE("G-evict: Stress-7b walks with streamed textures and mesh pages in small budgets" *
          doctest::test_suite("stress")) {
    // docs/geometry.md §9: no failed allocation and both categories within their budget on every
    // frame. Mip tails and coarse pages stay resident by construction (the renderer never drops
    // below them). FLIP against the preloaded scene is reported, not gated.
    constexpr std::uint64_t kTextures = std::uint64_t{256} << 20U;
    // About 480 MiB never stream: coarse pages, cluster tables and the per-frame task lists.
    constexpr std::uint64_t kGeometry = std::uint64_t{640} << 20U;
    const auto dir = stressCook();
    if (!dir) {
        return;
    }
    const std::vector<renderer::CameraDesc> path = cameraPath(*dir, "walk");
    rhi::DeviceDesc desc = stressDevice();
    desc.memoryBudgets.at(static_cast<std::size_t>(rhi::MemoryCategory::Textures)) = kTextures;
    desc.memoryBudgets.at(static_cast<std::size_t>(rhi::MemoryCategory::Geometry)) = kGeometry;
    WalkRun streamed;
    {
        SceneFixture f(desc, loadStreamed);
        streamed = walk(f, path);
    }
    const WalkRun preloaded = [&] {
        SceneFixture f(stressDevice(), loadStress);
        return walk(f, path);
    }();
    double worst = 0.0;
    for (std::size_t i = 0; i < streamed.displays.size(); ++i) {
        worst = std::max(worst, meanFlip(preloaded.displays.at(i), streamed.displays[i],
                                         kStressExtent.width, kStressExtent.height));
    }
    const auto report = [](std::string_view name, const CategoryRun& on, const CategoryRun& off,
                           std::uint64_t budget) {
        MESSAGE("G-evict: " << name << " peak " << (on.peak >> 20U) << " MiB of " << (budget >> 20U)
                            << " (preloaded " << (off.peak >> 20U) << " MiB); uploaded "
                            << (on.uploaded >> 20U) << " MiB, evicted " << on.evicted
                            << " parts, most missing " << on.maxMissing);
        CHECK(on.failed == 0);
        CHECK(on.peak <= budget);
        CHECK(on.uploaded > 0);
    };
    report("Textures", streamed.textures, preloaded.textures, kTextures);
    report("Geometry", streamed.geometry, preloaded.geometry, kGeometry);
    MESSAGE("G-evict: worst FLIP " << worst);
}

TEST_CASE("G-io: streaming adds at most 1 ms to the CPU frame p99 of the Stress-7b walk" *
          doctest::test_suite("stress")) {
    // docs/geometry.md §9: for optimized builds without validation. KAGAMI_IO=pread forces the
    // fallback backend; run the case under both.
    constexpr double kBoundMs = 1.0;
    const auto dir = stressCook();
    if (!dir) {
        return;
    }
    const std::vector<renderer::CameraDesc> path = cameraPath(*dir, "walk");
    const WalkRun preloaded = [&] {
        SceneFixture f(stressDevice(), loadStress);
        return walk(f, path);
    }();
    const WalkRun streamed = [&] {
        SceneFixture f(stressDevice(), loadStreamed);
        return walk(f, path);
    }();
    const double on = percentile(streamed.cpuMs, 0.99);
    const double off = percentile(preloaded.cpuMs, 0.99);
    // The backend AssetLibrary got: the same environment picks the same one.
    const auto backend = value(platform::AsyncReader::create(), "AsyncReader").backend();
    const std::string_view name = [backend] {
        switch (backend) {
        case platform::AsyncReader::Backend::Pread:
            return "pread";
        case platform::AsyncReader::Backend::IoUring:
            return "io_uring";
        case platform::AsyncReader::Backend::Iocp:
            return "iocp";
        }
        return "unknown";
    }();
    MESSAGE("G-io (" << name << "): CPU frame p99 " << on << " ms streaming, " << off
                     << " ms preloaded; p50 " << percentile(streamed.cpuMs, 0.5) << " / "
                     << percentile(preloaded.cpuMs, 0.5) << " ms; uploaded "
                     << (streamed.textures.uploaded >> 20U) << " MiB of textures, "
                     << (streamed.geometry.uploaded >> 20U) << " MiB of mesh pages");
    CHECK(on <= off + kBoundMs);
}

} // namespace kagami::test

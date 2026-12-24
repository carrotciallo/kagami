// SPDX-License-Identifier: Apache-2.0
// Target memory under the TransientTargets budget (#278): a resize needs the targets of one extent,
// and FitMemory renders at the highest scale whose targets fit.

#include "text_fixture.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace kagami::test {
namespace {

using renderer::Readback;

constexpr auto kCategory = rhi::MemoryCategory::TransientTargets;
constexpr platform::Extent kLarge{.width = 512, .height = 512};
constexpr platform::Extent kSmall{.width = 256, .height = 256};

/// One device whose free part of the category a pressure buffer sets: under GPU-assisted validation
/// every further device compiles all pipelines again.
struct LimitedFixture {
    static constexpr std::uint64_t kBudget = 512U << 20U;

    TextFixture t{{}, deviceDesc()};
    rhi::BufferHandle pressure;
    std::uint64_t pressureBytes = 0;

    [[nodiscard]] static rhi::DeviceDesc deviceDesc() {
        rhi::DeviceDesc desc;
        desc.memoryBudgets.at(static_cast<std::size_t>(kCategory)) = kBudget;
        return desc;
    }
    [[nodiscard]] rhi::Device& device() const { return *t.f.device; }

    /// The category's use without the pressure buffer.
    [[nodiscard]] std::uint64_t used() const {
        return device().memoryStats().categories.at(static_cast<std::size_t>(kCategory)).used -
               pressureBytes;
    }
    /// Leaves the renderer `bytes` of the category, no less than it uses now.
    void limit(std::uint64_t bytes) {
        device().destroyBuffer(pressure);
        unwrap(device().waitIdle(), "retire the old pressure");
        pressureBytes = 0;
        const auto before = used();
        pressure = value(device().createBuffer({.size = kBudget - bytes,
                                                .usage = rhi::BufferUsage::Storage,
                                                .category = kCategory}),
                         "reserve transient budget");
        pressureBytes = used() - before;
    }

    void render(const renderer::Upscaling& upscaling, platform::Extent extent) const {
        CAPTURE(extent.width);
        CAPTURE(extent.height);
        CHECK(t.f.render(frameWith(upscaling), {.extent = extent, .readbacks = Readback::Display},
                         rhi::kFramesInFlight + 1)
                  .display.size() == std::size_t{extent.width} * extent.height);
    }
    /// The category's use once only `extent` is rendered.
    [[nodiscard]] std::uint64_t steadyBytes(const renderer::Upscaling& upscaling,
                                            platform::Extent extent) const {
        render(upscaling, kSmall); // The resize drops the histories of other upscaling modes.
        render(upscaling, extent);
        unwrap(device().waitIdle(), "finish the steady frames");
        return used();
    }
    [[nodiscard]] platform::Extent internalExtent() const {
        return t.f.renderer->stats().internalExtent;
    }

    [[nodiscard]] static renderer::FrameDesc frameWith(const renderer::Upscaling& upscaling) {
        const auto camera = cameraAt({0.0, 0.0, 2.0});
        return {.camera = camera, .previousCamera = camera, .upscaling = upscaling};
    }
};

} // namespace

TEST_CASE("#278: a resize needs only the new extent's targets" * doctest::test_suite("gpu-smoke")) {
    LimitedFixture f;
    constexpr platform::Extent kOther{.width = 640, .height = 384};
    constexpr std::array<renderer::Upscaling, 2> kModes{renderer::NoUpscale{},
                                                        renderer::Taau{.renderScale = 0.75F}};
    for (const renderer::Upscaling& mode : kModes) {
        CAPTURE(mode.index());
        f.limit(LimitedFixture::kBudget / 2);
        const auto budget = std::max(f.steadyBytes(mode, kLarge), f.steadyBytes(mode, kOther));
        f.render(mode, kSmall);
        f.limit(budget);
        for (const platform::Extent extent : {kLarge, kOther, kLarge, kSmall, kOther}) {
            f.render(mode, extent);
        }
        f.render(mode, kSmall);
    }
}

TEST_CASE("#278: FitMemory renders natively or at the highest scale that fits" *
          doctest::test_suite("gpu-smoke")) {
    LimitedFixture f;
    const renderer::Upscaling fit = renderer::FitMemory{};
    const auto native = f.steadyBytes(renderer::NoUpscale{}, kLarge);
    const auto above = f.steadyBytes(renderer::Taau{.renderScale = 0.8125F}, kLarge);
    const auto budget = f.steadyBytes(renderer::Taau{.renderScale = 0.75F}, kLarge);
    REQUIRE(above > budget);
    REQUIRE(native > budget);
    f.render(fit, kSmall);
    f.limit(native);
    f.render(fit, kLarge);
    CHECK(f.internalExtent() == kLarge);

    f.render(fit, kSmall);
    f.limit(budget);
    constexpr platform::Extent kFitted{.width = 384, .height = 384};
    f.render(fit, kLarge);
    CHECK(f.internalExtent() == kFitted);
    f.render(fit, kSmall);
    CHECK(f.internalExtent() == kSmall);

    // The glyphs of a frame whose first attempts run out of memory still reach their page.
    render_2d::QuadBatcher& batcher = *f.t.batcher;
    const auto layout = f.t.layout("Kagami", {.pixelSize = 64.0F}, 512.0F);
    batcher.text(layout, 32.0F, 32.0F);
    f.t.atlas->waitForGlyphs();
    batcher.clear();
    batcher.text(layout, 32.0F, 32.0F);
    const auto text =
        f.t.f.render(LimitedFixture::frameWith(fit),
                     {.extent = kLarge,
                      .readbacks = Readback::Display,
                      .overlay = renderer::OverlayRecorder{
                          .record =
                              [](void* context, rg::RenderGraph& graph, rg::TextureId target,
                                 platform::Extent size) {
                                  return static_cast<render_2d::QuadBatcher*>(context)->record(
                                      graph, target, size);
                              },
                          .context = &batcher}});
    CHECK(f.internalExtent().width < kLarge.width);
    int brightest = 0;
    for (std::uint32_t y = 32; y < 112; ++y) {
        for (std::uint32_t x = 32; x < 288; ++x) {
            brightest = std::max(brightest, std::ranges::min(displayCode(text, x, y)));
        }
    }
    CHECK(brightest > 200);

    // Below the lowest scale the frame fails, and a smaller target renders again.
    unwrap(f.device().beginFrame(), "begin an oversized frame");
    const auto failed = f.t.f.renderer->renderFrame(
        LimitedFixture::frameWith(fit),
        {.extent = {.width = 2048, .height = 2048}, .readbacks = Readback::Display});
    REQUIRE_FALSE(failed.has_value());
    CHECK((failed.error().code == ErrorCode::OutOfMemory));
    CHECK(failed.error().message.contains("2048x2048 (internal 1024x1024)"));
    f.render(fit, kSmall);
    CHECK(f.internalExtent() == kSmall);

    f.render(fit, kLarge);
    REQUIRE(f.internalExtent() == kFitted);

    // Frames of another mode, rendered or out of memory, do not restart the search at native.
    unwrap(f.device().beginFrame(), "begin a native frame over budget");
    const auto capture = f.t.f.renderer->renderFrame(
        LimitedFixture::frameWith(renderer::NoUpscale{}), {.extent = kLarge});
    REQUIRE_FALSE(capture.has_value());
    CHECK((capture.error().code == ErrorCode::OutOfMemory));
    f.render(renderer::NoUpscale{}, kSmall);
    f.limit(native);
    f.render(fit, kLarge);
    CHECK(f.internalExtent() == kFitted);
}

TEST_CASE("FitMemory holds a frame budget below the scale that fits" *
          doctest::test_suite("gpu-smoke")) {
    LimitedFixture f;
    constexpr platform::Extent kFitted{.width = 384, .height = 384};
    const renderer::Upscaling ample = renderer::FitMemory{.frameBudgetMs = 1000.0F};
    const auto budget = f.steadyBytes(renderer::Taau{.renderScale = 0.75F}, kLarge);
    f.render(ample, kSmall);
    f.render(ample, kLarge);
    CHECK(f.internalExtent() == kLarge);
    f.render(ample, kSmall);
    f.limit(budget);
    f.render(ample, kLarge);
    CHECK(f.internalExtent() == kFitted);

    const renderer::Upscaling none = renderer::FitMemory{.frameBudgetMs = 0.001F};
    for (int i = 0; i < 12; ++i) {
        f.render(none, kLarge);
    }
    CHECK(f.internalExtent() == kSmall); // Half the target: the lowest scale.
}

TEST_CASE("#299: FitMemory starts a resize at the highest scale that fits" *
          doctest::test_suite("gpu-smoke")) {
    LimitedFixture f;
    const std::array glass{renderer::InstanceDesc{
        .mesh = f.t.f.addMesh(makeSphere(8, 8)),
        .material =
            f.t.f.addMaterial({.metallic = 0.0F, .roughness = 0.1F, .transmission = 1.0F})}};
    const auto fits = [&](const renderer::Upscaling& upscaling, platform::Extent extent,
                          std::span<const renderer::InstanceDesc> instances = {}) {
        auto frame = LimitedFixture::frameWith(upscaling);
        frame.instances = instances;
        unwrap(f.device().beginFrame(), "begin a frame");
        return f.t.f.renderer->renderFrame(frame, {.extent = extent}).has_value();
    };
    // The internal extent that trying every scale from native down finds.
    const auto search = [&](platform::Extent extent) {
        bool found = fits(renderer::NoUpscale{}, extent);
        for (int steps = 15; !found && steps >= 8; --steps) {
            found = fits(renderer::Taau{.renderScale = static_cast<float>(steps) / 16.0F}, extent);
        }
        REQUIRE(found);
        return f.internalExtent();
    };
    constexpr std::array<platform::Extent, 3> kExtents{{{.width = 800, .height = 600},
                                                        {.width = 1280, .height = 720},
                                                        {.width = 1600, .height = 900}}};
    const std::array best{search(kExtents[0]), search(kExtents[1]), search(kExtents[2])};
    REQUIRE(best[0] == kExtents[0]);
    REQUIRE(best[2].width < kExtents[2].width);

    const renderer::Upscaling fit = renderer::FitMemory{};
    REQUIRE(fits(fit, kExtents[0])); // Nothing is measured before the first search.
    constexpr std::array<std::size_t, 6> kResizes{2, 1, 2, 0, 1, 0};
    for (const std::size_t i : kResizes) {
        CAPTURE(kExtents.at(i).width);
        REQUIRE(fits(fit, kExtents.at(i)));
        CHECK(f.internalExtent() == best.at(i));
        REQUIRE(fits(fit, kExtents.at(i)));
        CHECK(f.internalExtent() == best.at(i));
    }

    // Glass takes histories of its own. Without it the measurement is too high, which the first
    // frame at the new extent corrects.
    REQUIRE(fits(fit, kExtents[1], glass));
    REQUIRE(fits(fit, kExtents[2]));
    REQUIRE(fits(fit, kExtents[2]));
    CHECK(f.internalExtent() == best[2]);
}

} // namespace kagami::test

// SPDX-License-Identifier: Apache-2.0
// The scene in a part of the target, and its image held under a changing overlay
// (docs/ui.md §2.5).

#include "renderer_fixtures.hpp"

#include <kagami/render_2d/quad_batcher.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace kagami::test {
namespace {

using render_2d::QuadBatcher;
using renderer::SceneMode;

constexpr platform::Extent kWindow{.width = 128, .height = 96};
constexpr renderer::TargetRect kViewport{.x = 37, .y = 11, .extent = {.width = 72, .height = 56}};

/// A lit box, and an overlay that covers what the test puts into it.
struct ViewportFixture : RendererFixture {
    renderer::Placement place = placeAt({0.1, 0.0, 0.0}, {1.0F, 1.0F, 1.0F});
    std::array<renderer::InstanceDesc, 1> instances{
        renderer::InstanceDesc{.mesh = addMesh(makeBox()),
                               .material = addMaterial({.baseColorFactor = {0.8F, 0.4F, 0.2F, 1}}),
                               .entity = 7,
                               .current = place,
                               .previous = place}};
    std::array<renderer::LightDesc, 1> lights{
        renderer::LightDesc{.type = renderer::LightType::Rect,
                            .placement = placeAt({0.0, 0.0, 4.0}, {1.0F, 1.0F, 1.0F}),
                            .intensity = 4000.0F,
                            .size = {1.0F, 1.0F}}};
    std::unique_ptr<QuadBatcher> overlay =
        value(QuadBatcher::create(*device, KAGAMI_SHADER_DIR), "QuadBatcher::create");
    std::uint32_t frameIndex = 0; ///< 0 resets the histories.

    [[nodiscard]] renderer::FrameTarget target(SceneMode scene) const {
        return {
            .extent = kWindow,
            .viewport = kViewport,
            .readbacks = renderer::Readback::Display,
            .overlay =
                renderer::OverlayRecorder{.record =
                                              [](void* context, rg::RenderGraph& graph,
                                                 rg::TextureId texture, platform::Extent extent) {
                                                  return static_cast<QuadBatcher*>(context)->record(
                                                      graph, texture, extent);
                                              },
                                          .context = overlay.get()},
            .scene = scene};
    }
    [[nodiscard]] renderer::FrameReadback draw(const renderer::FrameTarget& to) {
        const bool scene = to.scene != SceneMode::ShowHeld;
        unwrap(device->beginFrame(), "beginFrame");
        const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
        unwrap(renderer->renderFrame({.camera = camera,
                                      .previousCamera = camera,
                                      .instances = instances,
                                      .lights = lights,
                                      .indirectLighting = false,
                                      .resetHistory = frameIndex == 0,
                                      .frameIndex = scene ? frameIndex++ : 0},
                                     to),
               "renderFrame");
        return value(renderer->readback(), "readback");
    }
    /// In another view or mode; frame 0 resets the histories.
    [[nodiscard]] renderer::FrameReadback
    drawAs(const renderer::FrameTarget& to, renderer::DebugView view, std::uint32_t frame,
           renderer::Accumulation mode = renderer::Accumulation::Temporal) {
        const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
        unwrap(device->beginFrame(), "beginFrame");
        unwrap(renderer->renderFrame({.camera = camera,
                                      .previousCamera = camera,
                                      .instances = instances,
                                      .lights = lights,
                                      .indirectLighting = false,
                                      .accumulation = mode,
                                      .resetHistory = frame == 0,
                                      .view = view,
                                      .frameIndex = frame},
                                     to),
               "renderFrame");
        return value(renderer->readback(), "readback");
    }
    /// The last of `frames` frames after a reset.
    [[nodiscard]] renderer::FrameReadback restart(const renderer::FrameTarget& to,
                                                  std::uint32_t frames) {
        frameIndex = 0;
        for (std::uint32_t i = 1; i < frames; ++i) {
            (void)draw(to);
        }
        return draw(to);
    }
};

[[nodiscard]] std::uint32_t displayAt(const renderer::FrameReadback& r, std::uint32_t x,
                                      std::uint32_t y) {
    return r.display.at((std::size_t{y} * r.displayExtent.width) + x);
}

} // namespace

TEST_CASE("Viewport: a second batcher draws over the first, which is placed and clipped") {
    ViewportFixture f;
    const std::unique_ptr<QuadBatcher> below =
        value(QuadBatcher::create(*f.device, KAGAMI_SHADER_DIR), "QuadBatcher::create");
    below->clear();
    below->solid({0, 0, 100, 100}, 0xFF0000FFU); // More than the clip.
    f.overlay->clear();
    f.overlay->solid({12, 10, 2, 2}, 0x0000FFFFU);
    struct Both {
        QuadBatcher* below;
        QuadBatcher* above;
    } both{.below = below.get(), .above = f.overlay.get()};
    renderer::FrameTarget to = f.target(SceneMode::None);
    to.viewport.reset();
    to.overlay = renderer::OverlayRecorder{
        .record = [](void* context, rg::RenderGraph& graph, rg::TextureId texture,
                     platform::Extent extent) -> Result<rg::TextureId> {
            const Both& batchers = *static_cast<Both*>(context);
            return batchers.below
                ->record(graph, texture, extent,
                         {.x = 10, .y = 8, .clip = platform::Extent{.width = 6, .height = 5}})
                .and_then([&](rg::TextureId drawn) {
                    return batchers.above->record(graph, drawn, extent, {.over = true});
                });
        },
        .context = &both};
    unwrap(f.device->beginFrame(), "beginFrame");
    unwrap(f.renderer->renderFrame({}, to), "renderFrame");
    const renderer::FrameReadback read = value(f.renderer->readback(), "readback");
    CHECK((displayAt(read, 9, 9) & 0xFFFFFFU) == 0U);
    CHECK((displayAt(read, 10, 8) & 0xFFFFFFU) == 0x0000FFU);
    CHECK((displayAt(read, 15, 12) & 0xFFFFFFU) == 0x0000FFU);
    CHECK((displayAt(read, 12, 10) & 0xFFFFFFU) == 0xFF0000U);
    CHECK((displayAt(read, 16, 12) & 0xFFFFFFU) == 0U);
    CHECK((displayAt(read, 15, 13) & 0xFFFFFFU) == 0U);
}

TEST_CASE("Viewport: a scene in a part of the target is the one that has a target of its own") {
    ViewportFixture f;
    renderer::FrameTarget in = f.target(SceneMode::Render);
    in.readbacks =
        renderer::Readback::Display | renderer::Readback::Radiance | renderer::Readback::Pick;
    in.pickPixel = {36, 28}; // The middle of the viewport.
    renderer::FrameTarget alone = in;
    alone.extent = kViewport.extent;
    alone.viewport = {};
    const renderer::FrameReadback a = f.restart(in, 4);
    const renderer::FrameReadback b = f.restart(alone, 4);
    CHECK(a.width == kViewport.extent.width);
    CHECK(a.height == kViewport.extent.height);
    REQUIRE(a.display.size() == std::size_t{kWindow.width} * kWindow.height);
    CHECK(a.radiance == b.radiance);
    const renderer::PickHit pick = a.pick.value_or(renderer::PickHit{});
    CHECK(pick.hit);
    CHECK(pick.entity == 7);
    std::uint32_t different = 0;
    std::uint32_t lit = 0;
    for (std::uint32_t y = 0; y < kWindow.height; ++y) {
        for (std::uint32_t x = 0; x < kWindow.width; ++x) {
            const std::uint32_t dx = x - kViewport.x; // Wraps outside.
            const std::uint32_t dy = y - kViewport.y;
            const bool inside = dx < kViewport.extent.width && dy < kViewport.extent.height;
            const std::uint32_t expected = inside ? displayAt(b, dx, dy) : 0xFF000000U;
            different += displayAt(a, x, y) != expected ? 1U : 0U;
            lit += inside && expected != 0xFF000000U ? 1U : 0U;
        }
    }
    CHECK(different == 0);
    CHECK(lit > 200);
}

TEST_CASE("Viewport: the solid view traces no ray, and the lit one after it starts anew" *
          doctest::test_suite("gpu-smoke")) {
    ViewportFixture f;
    renderer::FrameTarget to = f.target(SceneMode::RenderAndHold);
    to.readbacks = renderer::Readback::Display | renderer::Readback::Pick;
    to.pickPixel = {36, 28};
    // The first frame would build the structures of the mesh.
    std::array<std::uint32_t, 2> colors{};
    for (std::uint32_t i = 0; i < 4; ++i) {
        const auto view = i < 2 ? renderer::DebugView::Solid : renderer::DebugView::SolidEntity;
        const renderer::FrameReadback read = f.drawAs(to, view, i);
        const renderer::GpuStats stats = f.renderer->stats();
        CHECK(stats.usedSolidView);
        CHECK_FALSE(stats.builtAccelerationStructures);
        CHECK_FALSE(stats.tracedRays);
        CHECK(read.pick.value_or(renderer::PickHit{}).entity == 7);
        colors.at(i / 2) = displayAt(read, kViewport.x + 36, kViewport.y + 28);
        CHECK(displayAt(read, kViewport.x + 1, kViewport.y + 1) != colors.at(i / 2));
    }
    CHECK(colors[0] != colors[1]);
    CHECK(displayAt(f.draw(f.target(SceneMode::ShowHeld)), kViewport.x + 36, kViewport.y + 28) ==
          colors[1]);
    CHECK(f.renderer->stats().blasLods.empty());

    std::vector<std::uint32_t> after;
    for (std::uint32_t i = 4; i < 8; ++i) {
        after = f.drawAs(to, renderer::DebugView::Lit, i).display;
    }
    CHECK(f.renderer->stats().tracedRays);
    CHECK_FALSE(f.renderer->stats().usedSolidView);
    CHECK(displayAt({.displayExtent = kWindow, .display = after}, kViewport.x + 36,
                    kViewport.y + 28) != colors[0]);
}

TEST_CASE("Viewport: a held image stays under a new overlay, and its histories go on" *
          doctest::test_suite("gpu-smoke")) {
    ViewportFixture f;
    const renderer::FrameTarget keep = f.target(SceneMode::RenderAndHold);
    renderer::FrameTarget next = keep;
    next.readbacks = renderer::Readback::Radiance;
    // Without a pause.
    (void)f.restart(keep, 4);
    const std::vector<float> steady = f.draw(next).radiance;

    const auto last = f.restart(keep, 4);
    // Over the scene and beside it.
    f.overlay->solid({20.0F, 20.0F, 40.0F, 10.0F}, 0xFFFFFFFFU);
    for (std::uint32_t i = 0; i <= rhi::kFramesInFlight; ++i) {
        const auto held = f.draw(f.target(SceneMode::ShowHeld));
        std::uint32_t different = 0;
        for (std::uint32_t y = 0; y < kWindow.height; ++y) {
            for (std::uint32_t x = 0; x < kWindow.width; ++x) {
                const bool covered = x >= 20 && x < 60 && y >= 20 && y < 30;
                const std::uint32_t expected = covered ? 0xFFFFFFFFU : displayAt(last, x, y);
                different += displayAt(held, x, y) != expected ? 1U : 0U;
            }
        }
        CHECK(different == 0);
    }
    std::vector<std::string> passes;
    for (const rg::PassTiming& pass : f.renderer->stats().passes) {
        passes.emplace_back(pass.name);
    }
    CHECK(passes.size() == 3); // The overlay, the encoding and the copy for this test.
    CHECK(std::ranges::contains(passes, "encode"));

    f.overlay->clear();
    CHECK(f.draw(next).radiance == steady);
}

TEST_CASE("Viewport: the probe measures a pixel, and false color shows its band") {
    ViewportFixture f;
    renderer::FrameTarget to = f.target(SceneMode::RenderAndHold);
    to.readbacks = renderer::Readback::Display | renderer::Readback::Radiance;
    constexpr std::array<std::uint32_t, 2> kPixel{36, 28};
    to.probePixel = kPixel;
    renderer::FrameReadback read;
    for (std::uint32_t i = 0; i < 4; ++i) {
        read = f.drawAs(to, renderer::DebugView::FalseColor, i);
    }
    const std::size_t at = ((std::size_t{kPixel[1]} * read.width) + kPixel[0]) * 4;
    const Vec3 radiance{read.radiance.at(at), read.radiance.at(at + 1), read.radiance.at(at + 2)};
    REQUIRE(read.probeRadiance.has_value());
    const Vec3 probed = read.probeRadiance.value_or(Vec3{});
    CHECK(probed.x == radiance.x);
    CHECK(probed.y == radiance.y);
    CHECK(probed.z == radiance.z);
    const float nits = read.probeNits.value_or(0.0F);
    CHECK(nits ==
          doctest::Approx((0.2627F * radiance.x) + (0.678F * radiance.y) + (0.0593F * radiance.z))
              .epsilon(0.001));
    CHECK(nits > 0.0F);
    // The background is black, in the lowest band.
    CHECK((displayAt(read, kViewport.x + 1, kViewport.y + 1) & 0xFFFFFFU) == 0x600010U);
    CHECK(displayAt(read, kViewport.x + 36, kViewport.y + 28) !=
          displayAt(read, kViewport.x + 1, kViewport.y + 1));

    // The held image can be measured too.
    renderer::FrameTarget held = f.target(SceneMode::ShowHeld);
    held.probePixel = kPixel;
    CHECK(f.draw(held).probeNits.value_or(0.0F) == nits);
}

TEST_CASE("Viewport: the held reference stands right of the border, the live image left of it") {
    ViewportFixture f;
    renderer::FrameTarget to = f.target(SceneMode::RenderAndHold);
    const auto last = [&](renderer::Accumulation mode) {
        renderer::FrameReadback read;
        for (std::uint32_t i = 0; i < 8; ++i) {
            read = f.drawAs(to, renderer::DebugView::Lit, i, mode);
        }
        return read;
    };
    const renderer::FrameReadback reference = last(renderer::Accumulation::Converge);
    const renderer::FrameReadback live = last(renderer::Accumulation::Temporal);
    to.referenceSplit = 0.5F;
    const renderer::FrameReadback split = last(renderer::Accumulation::Temporal);
    constexpr std::uint32_t kBorder = kViewport.extent.width / 2;
    std::uint32_t wrong = 0;
    std::uint32_t apart = 0;
    for (std::uint32_t y = kViewport.y; y < kViewport.y + kViewport.extent.height; ++y) {
        for (std::uint32_t x = 0; x < kViewport.extent.width; ++x) {
            const std::uint32_t a = displayAt(live, kViewport.x + x, y);
            const std::uint32_t b = displayAt(reference, kViewport.x + x, y);
            apart += a != b ? 1U : 0U;
            const std::uint32_t expected = x < kBorder ? a : b;
            wrong += x != kBorder && displayAt(split, kViewport.x + x, y) != expected ? 1U : 0U;
        }
    }
    CHECK(apart > 100); // Else the test shows nothing.
    CHECK(wrong == 0);
    CHECK((displayAt(split, kViewport.x + kBorder, kViewport.y + 5) & 0xFFFFFFU) == 0xA4A4A4U);
}

TEST_CASE("Viewport: a rectangle outside the target and a missing image are errors") {
    ViewportFixture f;
    const auto fails = [&](const renderer::FrameTarget& target) {
        return !f.renderer->renderFrame({}, target).has_value();
    };
    unwrap(f.device->beginFrame(), "beginFrame");
    renderer::FrameTarget target = f.target(SceneMode::None);
    for (const renderer::TargetRect rect :
         {renderer::TargetRect{.x = 60, .extent = {.width = 72, .height = 56}},
          renderer::TargetRect{.y = 0xFFFFFFFFU, .extent = {.width = 8, .height = 8}},
          renderer::TargetRect{.extent = {.width = 0, .height = 8}}}) {
        target.viewport = rect;
        CHECK(fails(target));
    }
    CHECK(fails(f.target(SceneMode::ShowHeld)));
    (void)f.draw(f.target(SceneMode::RenderAndHold));
    unwrap(f.device->beginFrame(), "beginFrame");
    target = f.target(SceneMode::ShowHeld);
    target.viewport = {}; // Another size than that of the image.
    CHECK(fails(target));
}

} // namespace kagami::test

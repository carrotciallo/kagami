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

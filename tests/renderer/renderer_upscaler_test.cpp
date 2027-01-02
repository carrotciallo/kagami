// SPDX-License-Identifier: Apache-2.0
// The upscalers (docs/rendering.md §7) at odd extents, across a change of scale and of upscaler.
// Their image quality is gate T (renderer_denoise_test.cpp).

#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::test {
namespace {

/// Mean radiance of all pixels and channels; every value must be finite.
[[nodiscard]] double meanRadiance(const renderer::FrameReadback& frame) {
    REQUIRE_FALSE(frame.radiance.empty());
    double sum = 0.0;
    std::size_t bad = 0;
    for (std::size_t i = 0; i < frame.radiance.size(); ++i) {
        if (i % 4 == 3) {
            continue; // alpha
        }
        bad += std::isfinite(frame.radiance[i]) ? 0U : 1U;
        sum += frame.radiance[i];
    }
    CHECK(bad == 0);
    return sum / (static_cast<double>(frame.radiance.size()) * 0.75);
}

TEST_CASE("upscalers keep the light of a scene at odd extents and across switches") {
    const RendererFixture f;
    using enum renderer::Upscaler;
    std::vector<renderer::Upscaler> upscalers{Oidn};
    const bool dlss = f.renderer->upscalerAvailable(DlssRr);
    if (environmentValue("KAGAMI_REQUIRE_DLSS") == "1") {
        REQUIRE(dlss);
    }
    if (dlss) {
        upscalers.insert(upscalers.end(), {DlssRr, Oidn});
    }
    const std::array instances{renderer::InstanceDesc{.mesh = f.addMesh(makeQuad()),
                                                      .material = f.addMaterial({}),
                                                      .current = placeAt({}),
                                                      .previous = placeAt({})}};
    const auto camera = cameraAt({0.0, 0.0, 2.0});
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .environment = {.radiance = {40.0F, 30.0F, 20.0F}}};
    renderer::FrameTarget target{.readbacks = renderer::Readback::Radiance};
    constexpr std::uint32_t kFrames = 24;
    // The second is too small for DLSS. OIDN has a ray of indirect light for one in 16 of the 36
    // pixels that the quad covers there.
    for (const platform::Extent extent : {platform::Extent{.width = 333, .height = 187},
                                          platform::Extent{.width = 40, .height = 27}}) {
        CAPTURE(extent.width);
        target.extent = extent;
        frame.upscaling = renderer::NoUpscale{};
        const double native = meanRadiance(f.render(frame, target, kFrames));
        // 0.434 and 0.057: both the sky and the quad are 30 times as bright as white, and the
        // outline between two such surfaces comes out too bright (docs/rendering.md §7.4).
        const double tolerance = extent.width == 40 ? 0.5 : 0.07;
        for (const auto upscaler : upscalers) {
            CAPTURE(static_cast<int>(upscaler));
            for (const float scale : {1.0F, 0.6F, 0.5F}) {
                CAPTURE(scale);
                frame.upscaling = renderer::Upscale{.renderScale = scale, .upscaler = upscaler};
                const double mean = meanRadiance(f.render(frame, target, kFrames));
                CHECK(std::abs((mean / native) - 1.0) <= tolerance);
            }
        }
        frame.upscaling = renderer::NativeSurfaces{};
        CHECK(std::abs((meanRadiance(f.render(frame, target, kFrames)) / native) - 1.0) <=
              tolerance);
        // A budget that no frame meets: dynamic resolution lowers the scale while histories live.
        for (const auto upscaler : upscalers) {
            CAPTURE(static_cast<int>(upscaler));
            frame.upscaling = renderer::Upscale{
                .renderScale = 1.0F, .frameBudgetMs = 1e-3F, .upscaler = upscaler};
            const double dynamic = meanRadiance(f.render(frame, target, 2 * kFrames));
            CHECK(std::abs((dynamic / native) - 1.0) <= tolerance);
        }
    }
}

} // namespace
} // namespace kagami::test

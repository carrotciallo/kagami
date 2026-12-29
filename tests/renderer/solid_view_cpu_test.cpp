// SPDX-License-Identifier: Apache-2.0
// Pure CPU unit checks for the editor solid view, false color, nit probe, and reference split
// API surface on kagami::renderer (RFC 0006 §3.8, ED1, ED5).

#include <kagami/renderer/renderer.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstdint>

namespace kagami::test {
namespace {

[[nodiscard]] constexpr int debugViewOrdinal(renderer::DebugView view) noexcept {
    switch (view) {
    case renderer::DebugView::Lit:
        return 0;
    case renderer::DebugView::InstanceIds:
        return 1;
    case renderer::DebugView::Solid:
        return 2;
    case renderer::DebugView::SolidEntity:
        return 3;
    case renderer::DebugView::FalseColor:
        return 4;
    }
    return -1;
}

} // namespace

TEST_CASE("Solid view: DebugView enumerators are distinct and cover all modes") {
    using renderer::DebugView;
    CHECK(debugViewOrdinal(DebugView::Lit) == 0);
    CHECK(debugViewOrdinal(DebugView::InstanceIds) == 1);
    CHECK(debugViewOrdinal(DebugView::Solid) == 2);
    CHECK(debugViewOrdinal(DebugView::SolidEntity) == 3);
    CHECK(debugViewOrdinal(DebugView::FalseColor) == 4);

    const renderer::FrameDesc frame{};
    CHECK(frame.view == DebugView::Lit);
}

TEST_CASE("Solid view: solidViewSupported reflects build configuration") {
#if defined(KAGAMI_SHIPPING) && KAGAMI_SHIPPING
    CHECK_FALSE(renderer::solidViewSupported());
#else
    CHECK(renderer::solidViewSupported());
#endif
}

TEST_CASE("Solid view: FrameTarget defaults leave probe and reference split disabled") {
    renderer::FrameTarget target{};
    CHECK_FALSE(target.probePixel.has_value());
    CHECK_FALSE(target.referenceSplit.has_value());
    CHECK(target.scene == renderer::SceneMode::Render);

    target.probePixel = std::array<std::uint32_t, 2>{12U, 34U};
    target.referenceSplit = 0.5F;
    REQUIRE(target.probePixel.has_value());
    CHECK((*target.probePixel)[0] == 12U);
    CHECK((*target.probePixel)[1] == 34U);
    REQUIRE(target.referenceSplit.has_value());
    CHECK(*target.referenceSplit == doctest::Approx(0.5F));
}

TEST_CASE("Solid view: FrameReadback and GpuStats default to inactive solid/probe fields") {
    const renderer::FrameReadback readback{};
    CHECK_FALSE(readback.probeNits.has_value());
    CHECK_FALSE(readback.probeRadiance.has_value());
    CHECK_FALSE(readback.pick.has_value());

    const renderer::GpuStats stats{};
    CHECK_FALSE(stats.usedSolidView);
    CHECK_FALSE(stats.builtAccelerationStructures);
    CHECK_FALSE(stats.tracedRays);
}

} // namespace kagami::test

// SPDX-License-Identifier: Apache-2.0
// The dynamic resolution controller (docs/rendering.md §7.3) on simulated frame times. White-box:
// includes engine/renderer/src.

#include "dynamic_resolution.hpp"

#include <doctest/doctest.h>

namespace kagami::test {

TEST_CASE("Dynamic resolution recovers from a passing overload") {
    constexpr float kNominal = 0.75F;
    renderer::DynamicResolution state{.scale = kNominal,
                                      .nominal = kNominal,
                                      .network = kNominal,
                                      .budget = 16.0F,
                                      .native = {.width = 3840, .height = 2160},
                                      .finestGiBlock = 1};
    // Milliseconds of a frame: the pixels, the network, and the GI rays, each as it grows.
    const auto run = [&](double load, int windows) {
        for (int i = 0; i < windows; ++i) {
            const double giMs = load * 1.5 / (state.giBlock * state.giBlock);
            const double ms = (load * 10.0 * state.scale * state.scale) +
                              (4.0 * state.network * state.network) + giMs;
            decide(state, ms, giMs);
        }
    };
    run(6.0, 40);
    CHECK(state.scale < 0.5F);
    CHECK(state.network < 0.6F);
    CHECK(state.network >= state.scale);
    CHECK(state.giBlock == renderer::kMostGiBlock);

    run(1.0, 80);
    CHECK(state.scale == kNominal);
    CHECK(state.network == kNominal);
    CHECK(state.giBlock == 1);
}

TEST_CASE("Dynamic resolution restarts the window count when the network changes direction") {
    renderer::DynamicResolution state{.scale = 0.5F,
                                      .nominal = 0.75F,
                                      .network = 0.5F,
                                      .budget = 16.0F,
                                      .native = {.width = 3840, .height = 2160}};
    decide(state, 30.0, 0.0); // Drop the scale below the network.
    decide(state, 15.0, 0.0);
    decide(state, 15.0, 0.0);
    decide(state, 4.0, 0.0); // Third shrink request, but the scale recovers.
    REQUIRE(state.scale == 0.5F);
    for (int i = 0; i < 3; ++i) {
        decide(state, 4.0, 0.0);
        CHECK(state.network == 0.5F);
    }
    decide(state, 4.0, 0.0);
    CHECK(state.network == 0.5625F);
}

} // namespace kagami::test

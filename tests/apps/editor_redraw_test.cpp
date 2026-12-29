// SPDX-License-Identifier: Apache-2.0
#include "redraw.hpp"

#include <doctest/doctest.h>

#include <cstdint>

namespace {
using kagami::editor::Redraw;
using kagami::renderer::SceneMode;

constexpr kagami::platform::Extent kSize{.width = 800, .height = 600};

/// Draws what `redraw` asks for until it asks for nothing; returns how many frames had the scene.
std::uint32_t settle(Redraw& redraw) {
    std::uint32_t frames = 0;
    while (const auto mode = redraw.next(true)) {
        frames += *mode == SceneMode::RenderAndHold ? 1U : 0U;
        redraw.drawn(*mode);
        REQUIRE(frames <= Redraw::kSettleFrames);
    }
    return frames;
}

TEST_CASE("ED0c: a scene that stands still is held") {
    Redraw redraw;
    CHECK(redraw.resize(kSize));
    CHECK(settle(redraw) == Redraw::kSettleFrames);
    CHECK_FALSE(redraw.next(true).has_value());

    redraw.overlayChanged();
    CHECK(redraw.next(true) == SceneMode::ShowHeld);
    CHECK(redraw.next(true) == SceneMode::ShowHeld); // Until a frame could be drawn.
    redraw.drawn(SceneMode::ShowHeld);
    CHECK_FALSE(redraw.next(true).has_value());
}

TEST_CASE("ED0c: each change of the scene starts the frames again") {
    Redraw redraw;
    redraw.resize(kSize);
    settle(redraw);
    redraw.sceneChanged();
    redraw.drawn(SceneMode::RenderAndHold);
    redraw.sceneChanged();
    CHECK(settle(redraw) == Redraw::kSettleFrames);

    CHECK_FALSE(redraw.resize(kSize));
    CHECK_FALSE(redraw.next(true).has_value());
    CHECK(redraw.resize({.width = 801, .height = 600}));
    CHECK(settle(redraw) == Redraw::kSettleFrames);
}

TEST_CASE("ED0c: a hidden scene is not drawn, and starts anew when it shows") {
    Redraw redraw;
    redraw.resize(kSize);
    CHECK(redraw.next(false) == SceneMode::None); // The first picture of the panels.
    redraw.drawn(SceneMode::None);
    CHECK_FALSE(redraw.next(false).has_value());
    settle(redraw);
    redraw.overlayChanged();
    redraw.drawn(SceneMode::None);
    CHECK(settle(redraw) == Redraw::kSettleFrames);
}

TEST_CASE("ED5: the reference is made once the scene stands still, and shows after it") {
    Redraw redraw;
    redraw.resize(kSize);
    redraw.setCompare(true);
    std::uint32_t converged = 0;
    std::uint32_t others = 0;
    const auto finish = [&] {
        while (const auto mode = redraw.next(true)) {
            ++(redraw.converging() ? converged : others);
            redraw.drawn(*mode);
            REQUIRE(converged + others <= 2 * (Redraw::kReferenceFrames + Redraw::kSettleFrames));
        }
    };
    finish();
    CHECK(converged == Redraw::kReferenceFrames);
    CHECK(others == 2 * Redraw::kSettleFrames);
    CHECK(redraw.reference() == 1.0F);

    redraw.sceneNeeded(); // The same scene: the reference stays.
    finish();
    CHECK(converged == Redraw::kReferenceFrames);
    redraw.sceneRefined();
    CHECK(redraw.reference() == 1.0F);
    redraw.sceneChanged();
    CHECK(redraw.reference() == 0.0F);
    while (!redraw.converging()) {
        redraw.drawn(SceneMode::RenderAndHold);
    }
    redraw.drawn(SceneMode::RenderAndHold);
    CHECK(redraw.reference() > 0.0F);
    redraw.sceneNeeded(); // A frame of another kind ends the mean.
    redraw.drawn(SceneMode::RenderAndHold);
    CHECK(redraw.reference() == 0.0F);
    CHECK(redraw.converging());
}
} // namespace

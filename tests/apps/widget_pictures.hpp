// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "golden.hpp"
#include "text_fixture.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <string>

namespace kagami::test {

/// An error that shows when one flips between two pictures, and the share of pixels that may have
/// one: drivers round differently at the edges of glyphs.
inline constexpr float kVisible = 0.1F;
inline constexpr double kVisibleShare = 0.0002;

struct Pictures {
    TextFixture t;
    render_2d::FontId numbers =
        value(t.fonts.addFont(value(platform::readFile(KAGAMI_FONT_DIR "/NotoSansMono-Regular.ttf"),
                                    "readFile")),
              "addFont");

    /// `act` brings a new page into the state to show, at the content scales 1 to `scales`.
    template <typename Page, typename Act>
    void check(const std::string& name, std::uint32_t scales, const Act& act) {
        for (std::uint32_t scale = 1; scale <= scales; ++scale) {
            const std::array font{t.chain.back()}; // Noto Sans SC alone, as in the editor.
            Page page(t.fonts, font, numbers);
            page.viewport = {800 * scale, 700 * scale, static_cast<double>(scale)};
            page.frame();
            page.frame(); // Lists need a layout for their rows.
            act(page);
            page.frame();
            page.shownTree().advance(1.0F); // Past the fades.
            for (int i = 0; i < 2; ++i) { // The second pass has the glyphs the first one asked for.
                t.batcher->clear();
                page.shownTree().draw(*t.batcher);
                t.atlas->waitForGlyphs();
            }
            const auto shown = compareGolden(
                std::format("widgets_{}_{}x", name, scale),
                t.renderOverlay({.width = page.viewport.width, .height = page.viewport.height},
                                rhi::DisplayEncoding::Sdr));
            const auto wrong =
                std::ranges::count_if(shown.error, [](float e) { return e > kVisible; });
            CAPTURE(name);
            CAPTURE(scale);
            MESSAGE(name << " " << scale << "x: mean FLIP " << shown.mean << ", " << wrong
                         << " pixels differ visibly");
            CHECK(static_cast<double>(wrong) <=
                  kVisibleShare * page.viewport.width * page.viewport.height);
        }
    }
};

} // namespace kagami::test

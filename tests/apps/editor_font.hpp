// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/platform/system.hpp>
#include <kagami/render_2d/text.hpp>

#include <doctest/doctest.h>

#include <array>

namespace kagami::test {

struct EditorFont {
    render_2d::FontLibrary fonts;
    std::array<render_2d::FontId, 2> chain{load(KAGAMI_EDITOR_FONT), load(KAGAMI_NUMBER_FONT)};
    render_2d::FontId numbers = chain[1];

    render_2d::FontId load(const char* file) {
        const auto bytes = platform::readFile(file);
        REQUIRE(bytes);
        return fonts.addFont(*bytes).value();
    }
};

inline const EditorFont& editorFont() {
    static const EditorFont font;
    return font;
}

} // namespace kagami::test

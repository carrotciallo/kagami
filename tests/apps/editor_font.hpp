// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/platform/system.hpp>
#include <kagami/render_2d/text.hpp>

#include <doctest/doctest.h>

#include <array>

namespace kagami::test {

struct EditorFont {
    render_2d::FontLibrary fonts;
    std::array<render_2d::FontId, 1> chain{load()};

    render_2d::FontId load() {
        const auto bytes = platform::readFile(KAGAMI_EDITOR_FONT);
        REQUIRE(bytes);
        return fonts.addFont(*bytes).value();
    }
};

inline const EditorFont& editorFont() {
    static const EditorFont font;
    return font;
}

} // namespace kagami::test

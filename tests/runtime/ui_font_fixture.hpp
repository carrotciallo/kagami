// SPDX-License-Identifier: Apache-2.0
#pragma once

// The fonts of assets/fonts as a cooked font set. Aborts when they cannot be loaded.

#include "cook_output.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/ui_fonts.hpp>

#include <array>
#include <filesystem>
#include <utility>

namespace kagami::test {

/// Faces "latin", "arabic", "hebrew" and "chinese", in this order for every locale but "zh", where
/// "chinese" comes first.
[[nodiscard]] inline runtime::UiFonts cookedFonts() {
    constexpr std::array kFiles{std::pair{"latin", "NotoSans-Regular.ttf"},
                                std::pair{"arabic", "NotoSansArabic-Regular.ttf"},
                                std::pair{"hebrew", "NotoSansHebrew-Regular.ttf"},
                                std::pair{"chinese", "NotoSansSC-Regular.otf"}};
    const ScratchDir directory("ui-fonts");
    CookOutput output(directory.path());
    runtime::FontSet set{.fallback = {0, 1, 2, 3},
                         .locales = {{.name = "zh", .chain = {3, 0, 1, 2}}}};
    for (const auto& [name, file] : kFiles) {
        const Guid guid = deriveGuid(Guid{}, name);
        const auto bytes = platform::readFile(std::filesystem::path(KAGAMI_FONT_DIR) / file);
        KAGAMI_ASSERT(bytes.has_value(), "a font of assets/fonts is missing");
        output.add(guid, runtime::cooked::AssetType::Font, *bytes);
        set.faces.push_back({.name = name, .font = guid});
    }
    const Guid guid = deriveGuid(Guid{}, "font-set");
    output.add(guid, runtime::cooked::AssetType::FontSet, runtime::writeFontSet(set));
    output.finish();
    auto fonts = runtime::AssetLibrary::open(directory.path())
                     .and_then([&guid](const runtime::AssetLibrary& assets) {
                         return runtime::UiFonts::load(assets, guid);
                     });
    KAGAMI_ASSERT(fonts.has_value(), "the cooked fonts do not load");
    return std::move(*fonts);
}

} // namespace kagami::test

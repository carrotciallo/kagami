// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "gpu_test_support.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/render_2d/text.hpp>

#include <cstddef>
#include <filesystem>
#include <vector>

namespace kagami::test {

/// The fonts of assets/fonts, in fallback order.
struct BundledFonts {
    std::vector<std::vector<std::byte>> fontFiles;
    render_2d::FontLibrary fonts;
    std::vector<render_2d::FontId> chain;

    BundledFonts() {
        for (const char* name : {"NotoSans-Regular.ttf", "NotoSansArabic-Regular.ttf",
                                 "NotoSansHebrew-Regular.ttf", "NotoSansSC-Regular.otf"}) {
            fontFiles.push_back(
                value(platform::readFile(std::filesystem::path(KAGAMI_FONT_DIR) / name), name));
            chain.push_back(value(fonts.addFont(fontFiles.back()), "addFont"));
        }
    }
};

} // namespace kagami::test

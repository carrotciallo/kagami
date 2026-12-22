// SPDX-License-Identifier: Apache-2.0
// Text rendering (docs/ui.md §4.1, gate G-text): MSDF glyph quads on menu-only frames against
// supersampled outlines, for geometry and for stem weight.

#include "glyph_raster.hpp"
#include "ldr_flip.hpp"
#include "renderer_fixtures.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/render_2d/glyph_atlas.hpp>
#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/shader_lib/ui.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::test {
namespace {

using namespace render_2d; // NOLINT(google-build-using-namespace): this file tests that module.

constexpr std::uint32_t kWhite = 0xFFFFFFFFU;
constexpr std::uint32_t kBlack = 0x000000FFU;
constexpr float kMargin = 6.0F;

struct TextFixture {
    RendererFixture f;
    std::vector<std::vector<std::byte>> fontFiles;
    FontLibrary fonts;
    std::vector<FontId> chain;
    std::unique_ptr<JobSystem> jobs = value(JobSystem::create({}), "JobSystem::create");
    std::unique_ptr<GlyphAtlas> atlas;
    std::unique_ptr<QuadBatcher> batcher;

    explicit TextFixture(const GlyphAtlasDesc& desc = {}) {
        for (const char* name : {"NotoSans-Regular.ttf", "NotoSansArabic-Regular.ttf",
                                 "NotoSansHebrew-Regular.ttf", "NotoSansSC-Regular.otf"}) {
            std::ifstream file(std::filesystem::path(KAGAMI_FONT_DIR) / name, std::ios::binary);
            REQUIRE_MESSAGE(file.good(), "missing font " << name);
            const std::vector<char> chars{std::istreambuf_iterator<char>(file), {}};
            const auto bytes = std::as_bytes(std::span(chars));
            fontFiles.emplace_back(bytes.begin(), bytes.end());
            chain.push_back(value(fonts.addFont(fontFiles.back()), "addFont"));
        }
        atlas = std::make_unique<GlyphAtlas>(fonts, *jobs, desc);
        batcher = value(QuadBatcher::create(*f.device, KAGAMI_SHADER_DIR, atlas.get()),
                        "QuadBatcher::create");
    }

    [[nodiscard]] TextLayout layout(const std::string& text, TextStyle style,
                                    float maxWidth) const {
        const std::array runs{
            TextStyleRun{.endByte = static_cast<std::uint32_t>(text.size()), .style = style}};
        return value(layoutParagraph(fonts, chain, runs, text, maxWidth, TextAlign::Start),
                     "layoutParagraph");
    }

    /// Green channel of a menu-only frame, linear with 1.0 = UI white. `draw` fills the batcher and
    /// runs again once the glyphs it asked for are ready.
    template <typename Draw>
    [[nodiscard]] std::vector<double> render(platform::Extent extent, const Draw& draw) {
        draw();
        atlas->waitForGlyphs();
        draw();
        return renderRecorded(extent);
    }
    [[nodiscard]] std::vector<double> renderRecorded(platform::Extent extent) const {
        const auto frame =
            f.render({}, {.extent = extent,
                          .encoding = rhi::DisplayEncoding::Scrgb,
                          .readbacks = renderer::Readback::Display,
                          .overlay =
                              renderer::OverlayRecorder{
                                  .record =
                                      [](void* context, rg::RenderGraph& graph,
                                         rg::TextureId target, platform::Extent size) {
                                          return static_cast<QuadBatcher*>(context)->record(
                                              graph, target, size);
                                      },
                                  .context = batcher.get()},
                          .paperWhiteNits = 80.0F,
                          .scene3d = false});
        std::vector<double> image;
        for (std::uint32_t y = 0; y < frame.height; ++y) {
            for (std::uint32_t x = 0; x < frame.width; ++x) {
                image.push_back(scrgbAt(frame, x, y, 1));
            }
        }
        return image;
    }
};

[[nodiscard]] double encoded(double linear) {
    const double v = std::clamp(linear, 0.0, 1.0);
    return v <= 0.0031308 ? 12.92 * v : (1.055 * std::pow(v, 1.0 / 2.4)) - 0.055;
}

[[nodiscard]] double sum(std::span<const double> values) {
    return std::reduce(values.begin(), values.end());
}

struct TextCase {
    const char* name;
    const char* text;
    float pixelSize;
};

constexpr const char* kLatin = "Hamburgefonstiv 0123456789 (ABC) & \"quick\" foxes jump over it.";
constexpr const char* kCjk = "\u5929\u5730\u7384\u9EC4\u5B87\u5B99\u6D2A\u8352\uFF0C\u65E5\u6708"
                             "\u76C8\u8FB0\u5BBF\u5217\u5F20\u3002\u8D62\u8B66\u9732\u7586\u56CA";
constexpr const char* kArabic = "\u0645\u0631\u062D\u0628\u0627 \u0628\u0627\u0644\u0639\u0627"
                                "\u0644\u0645 \u0643\u064A\u0641 \u062D\u0627\u0644\u0643";
constexpr const char* kHebrew = "\u05E9\u05DC\u05D5\u05DD \u05E2\u05D5\u05DC\u05DD \u05D1\u05D5"
                                "\u05E7\u05E8 \u05D8\u05D5\u05D1";
constexpr const char* kMixed = "Level 12 \u05E9\u05DC\u05D5\u05DD (abc) \u0645\u0631\u062D\u0628"
                               "\u0627 34 \u5B87\u5B99 end";

constexpr std::array kCases{
    TextCase{"latin 12", kLatin, 12.0F},   TextCase{"latin 16", kLatin, 16.0F},
    TextCase{"latin 32", kLatin, 32.0F},   TextCase{"cjk 12", kCjk, 12.0F},
    TextCase{"cjk 14", kCjk, 14.0F},       TextCase{"cjk 24", kCjk, 24.0F},
    TextCase{"arabic 16", kArabic, 16.0F}, TextCase{"hebrew 16", kHebrew, 16.0F},
    TextCase{"mixed 16", kMixed, 16.0F},
};

constexpr platform::Extent kExtent{.width = 320, .height = 200};

struct Measured {
    double flip = 0.0;   ///< Mean over the inked pixels, without the remap, linearly blended.
    double weight = 0.0; ///< With it: stem coverage over that of blending encoded values.
};

/// `image` shows white text on black, or black on white, whose true coverage is `reference`.
[[nodiscard]] Measured measure(std::span<const double> image, std::span<const double> reference,
                               bool onWhite) {
    std::vector<float> plain;
    std::vector<float> expected;
    double weight = 0.0;
    for (std::size_t i = 0; i < image.size(); ++i) {
        const double linear = std::clamp(image[i], 0.0, 1.0);
        // The remap is a power of the coverage (white text) or of its complement (black text), so
        // the plain coverage can be recovered from the frame.
        plain.insert(plain.end(), 3,
                     static_cast<float>(std::pow(linear, 1.0 / double{gpu::kUiTextGamma})));
        expected.insert(expected.end(), 3,
                        static_cast<float>(onWhite ? 1.0 - reference[i] : reference[i]));
        weight += onWhite ? 1.0 - encoded(linear) : encoded(linear);
    }
    const auto linearImage = [](const std::vector<float>& pixels) {
        return ldr_flip::Image{.width = kExtent.width,
                               .height = kExtent.height,
                               .pixels = std::span<const float>(pixels),
                               .encoding = ldr_flip::Encoding::Linear};
    };
    const auto comparison =
        value(ldr_flip::compare(linearImage(expected), linearImage(plain)), "FLIP");
    // The empty background would hide any error in a mean over the frame.
    double flip = 0.0;
    double inked = 0.0;
    for (std::size_t i = 0; i < image.size(); ++i) {
        const double background = onWhite ? 1.0 : 0.0;
        if (reference[i] > 0.0 || std::abs(image[i] - background) > 0.01) {
            flip += comparison.error[i];
            inked += 1.0;
        }
    }
    return {.flip = flip / inked, .weight = weight / sum(reference)};
}

constexpr std::uint32_t kReach = 5;

/// Distance from pixel (x, y) to the nearest one with at least `coverage`, both at their centers;
/// infinite past kReach pixels per axis.
[[nodiscard]] double distanceToInk(std::span<const double> image, std::uint32_t x, std::uint32_t y,
                                   double coverage) {
    double nearest = std::numeric_limits<double>::infinity();
    for (std::uint32_t py = y - kReach; py <= y + kReach; ++py) {
        for (std::uint32_t px = x - kReach; px <= x + kReach; ++px) {
            if (image[(std::size_t{py} * kExtent.width) + px] >= coverage) {
                nearest = std::min(
                    nearest, std::hypot(static_cast<double>(px) - x, static_cast<double>(py) - y));
            }
        }
    }
    return nearest;
}

} // namespace

TEST_CASE("G-text: glyph geometry and stem weight match supersampled outlines") {
    TextFixture t;
    const float x = kMargin + 0.3F; // Off the pixel grid; advances add every other phase.
    for (const TextCase& c : kCases) {
        const auto layout = [&](std::uint32_t color) {
            return t.layout(c.text, {.color = color, .pixelSize = c.pixelSize},
                            static_cast<float>(kExtent.width) - (2.0F * kMargin));
        };
        const std::vector<double> reference =
            rasterizeText(t.fontFiles, layout(kWhite), x, kMargin, kExtent.width, kExtent.height);
        REQUIRE(sum(reference) > 50.0);
        for (const TextLayoutLine& line : layout(kWhite).lines) {
            REQUIRE(std::ranges::none_of(
                line.glyphs, [](const LayoutGlyph& g) { return g.glyph.glyph == 0; })); // .notdef
        }
        for (const bool onWhite : {false, true}) {
            CAPTURE(c.name);
            CAPTURE(onWhite);
            const TextLayout text = layout(onWhite ? kBlack : kWhite);
            const std::vector<double> image = t.render(kExtent, [&] {
                t.batcher->clear();
                t.batcher->solid({0.0F, 0.0F, 320.0F, 200.0F}, onWhite ? kWhite : kBlack);
                t.batcher->text(text, x, kMargin);
            });
            const Measured m = measure(image, reference, onWhite);
            MESSAGE(std::string(c.name), onWhite ? ", black on white" : ", white on black",
                    ": ink FLIP ", m.flip, ", weight ", m.weight);
            CHECK(m.flip <= 0.06);
            CHECK(m.weight == doctest::Approx(1.0).epsilon(0.05));
        }
    }
}

TEST_CASE("Text outlines grow every edge by their width, and underlines join their run") {
    TextFixture t;
    constexpr float kWidth = 2.0F;
    const TextLayout layout = t.layout("Rag \u5B87", {.pixelSize = 32.0F}, 300.0F);
    const std::vector<double> reference =
        rasterizeText(t.fontFiles, layout, kMargin, kMargin, kExtent.width, kExtent.height);
    const auto outline = [&](float width) {
        return t.render(kExtent, [&] {
            t.batcher->clear();
            t.batcher->textOutline(layout, kMargin, kMargin, kWhite, width);
        });
    };
    CHECK(sum(outline(0.0F)) == doctest::Approx(sum(reference)).epsilon(0.02));
    const std::vector<double> grown = outline(kWidth);
    // The shape's edge is within a pixel diagonal of the nearest half-covered pixel, and nothing of
    // it lies past the nearest pixel it touches.
    std::uint32_t missing = 0;
    std::uint32_t spilled = 0;
    for (std::uint32_t y = kReach; y < kExtent.height - kReach; ++y) {
        for (std::uint32_t x = kReach; x < kExtent.width - kReach; ++x) {
            const double value = grown[(std::size_t{y} * kExtent.width) + x];
            missing +=
                value < 0.95 && distanceToInk(reference, x, y, 0.5) <= kWidth - 0.75 ? 1U : 0U;
            spilled +=
                value > 0.05 && distanceToInk(reference, x, y, 1e-6) >= kWidth + 1.5 ? 1U : 0U;
        }
    }
    CHECK(missing == 0);
    CHECK(spilled == 0);

    const auto area = [&](bool underline) {
        const TextLayout line =
            t.layout("nnn nnn", {.pixelSize = 32.0F, .underline = underline}, 300.0F);
        const double covered = sum(t.render(kExtent, [&] {
            t.batcher->clear();
            t.batcher->text(line, kMargin, kMargin);
        }));
        return std::pair{covered, static_cast<double>(line.lines.front().width)};
    };
    const auto [with, width] = area(true);
    CHECK(with - area(false).first == doctest::Approx(width * 2.0).epsilon(1e-2));
}

TEST_CASE("Text survives atlas eviction: an evicted glyph renders the same again") {
    // One CJK glyph per page and two pages: every third text evicts the first.
    TextFixture t({.pageSize = 64, .maxPages = 2});
    const auto draw = [&](const char* text) {
        const TextLayout layout = t.layout(text, {.pixelSize = 32.0F}, 300.0F);
        const std::vector<double> image = t.render(kExtent, [&] {
            t.batcher->clear();
            t.batcher->text(layout, kMargin, kMargin);
        });
        REQUIRE(sum(image) > 50.0);
        return image;
    };
    const std::vector<double> first = draw("\u5929");
    for (const char* other : {"\u5730", "\u7384", "\u9EC4"}) {
        CHECK(draw(other) != first);
    }
    CHECK(t.atlas->pageCount() == 2);
    CHECK(draw("\u5929") == first);
}

} // namespace kagami::test

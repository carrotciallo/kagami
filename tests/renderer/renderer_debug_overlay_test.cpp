// SPDX-License-Identifier: Apache-2.0
// Debug overlay (docs/ui.md §7) on menu-only SDR frames: drawing over the UI, input and scale.

#include "text_fixture.hpp"

#include <kagami/render_2d/debug_overlay.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace kagami::test {
namespace {

using render_2d::DebugOverlay;

constexpr platform::Extent kExtent{.width = 400, .height = 300};
constexpr std::uint32_t kQuad = 0x2040E0FFU;
constexpr std::array<int, 3> kQuadCode{0x20, 0x40, 0xE0};
constexpr std::array<int, 3> kBlack{0, 0, 0};

struct OverlayFixture {
    TextFixture t;
    std::unique_ptr<DebugOverlay> overlay =
        value(DebugOverlay::create(*t.f.device, KAGAMI_SHADER_DIR), "DebugOverlay::create");
    std::array<char, 16> name{};
    bool quads = false;

    /// One frame of a 200x150 window at (16, 16) logical pixels, over a full-screen quad if
    /// `quads`.
    renderer::FrameReadback frame(bool window = true, double scale = 1.0) {
        overlay->begin({kExtent.width, kExtent.height, scale}, 1.0F / 60.0F);
        if (window) {
            if (overlay->beginWindow("Stats", 200.0F, 150.0F)) {
                overlay->input("name", name);
                const std::array rows{DebugOverlay::Row{.name = "Triangles", .value = "123456"}};
                overlay->table("rows", rows);
            }
            overlay->endWindow();
        }
        t.batcher->clear();
        if (quads) {
            t.batcher->solid({0, 0, 400, 300}, kQuad);
        }
        return t.f.render(
            {}, {.extent = kExtent,
                 .encoding = rhi::DisplayEncoding::Sdr,
                 .readbacks = renderer::Readback::Display,
                 .overlay =
                     renderer::OverlayRecorder{.record = &OverlayFixture::record, .context = this},
                 .scene3d = false});
    }

    static Result<rg::TextureId> record(void* context, rg::RenderGraph& graph, rg::TextureId target,
                                        platform::Extent extent) {
        auto& self = *static_cast<OverlayFixture*>(context);
        const auto ui = self.t.batcher->record(graph, target, extent);
        if (!ui) {
            return ui;
        }
        return self.overlay->record(graph, *ui, extent,
                                    self.quads ? rhi::LoadOp::Load : rhi::LoadOp::Clear);
    }

    [[nodiscard]] bool move(double x, double y) const {
        return overlay->push(platform::MouseMoveEvent{x, y});
    }
    [[nodiscard]] bool press(bool down) const {
        return overlay->push(platform::MouseButtonEvent{platform::MouseButton::Left, down});
    }
};

[[nodiscard]] int brightest(const renderer::FrameReadback& r, std::uint32_t x0, std::uint32_t y0,
                            std::uint32_t x1, std::uint32_t y1) {
    int best = 0;
    for (std::uint32_t y = y0; y < y1; ++y) {
        for (std::uint32_t x = x0; x < x1; ++x) {
            best = std::max(best, std::ranges::min(displayCode(r, x, y)));
        }
    }
    return best;
}

} // namespace

TEST_CASE("Debug overlay draws its windows in place, over the UI or alone") {
    OverlayFixture f;
    f.frame(); // The first frame asks for its glyphs and sizes the window.
    const auto alone = f.frame();
    // The title bar of ImGui's dark style is opaque: its sRGB color reads back unchanged.
    const auto title = displayCode(alone, 190, 24);
    CHECK(std::abs(title[0] - 41) <= 1);
    CHECK(std::abs(title[1] - 74) <= 1);
    CHECK(std::abs(title[2] - 122) <= 1);
    CHECK(brightest(alone, 16, 40, 216, 166) > 200); // Text.
    CHECK(displayCode(alone, 230, 100) == kBlack);
    CHECK(displayCode(alone, 100, 180) == kBlack);

    f.quads = true;
    const auto over = f.frame();
    CHECK(displayCode(over, 190, 24) == title);
    CHECK(displayCode(over, 230, 100) == kQuadCode);
    CHECK(brightest(over, 16, 40, 216, 166) > 200);

    const auto closed = f.frame(false);
    CHECK(displayCode(closed, 190, 24) == kQuadCode);
}

TEST_CASE("Debug overlay takes input inside its windows and edits text") {
    OverlayFixture f;
    f.frame();
    f.frame();
    CHECK_FALSE(f.move(300, 250));
    f.frame();
    CHECK_FALSE(f.press(true)); // Outside: the application's.
    CHECK_FALSE(f.press(false));
    f.frame();
    CHECK_FALSE(f.overlay->push(platform::TextEvent{{'x'}}));
    f.frame();

    CHECK_FALSE(f.move(60, 48)); // The text field, below the title bar.
    f.frame();
    CHECK(f.press(true));
    f.frame();
    CHECK_FALSE(f.press(false));
    f.frame();
    const auto on = f.overlay->takeTextInputState().value_or(platform::TextInputState{});
    CHECK(on.enabled);
    CHECK(on.cursorRect.x > 16);
    CHECK(on.cursorRect.height > 8);
    CHECK_FALSE(f.overlay->takeTextInputState().has_value());

    CHECK(f.overlay->push(platform::TextEvent{{'a'}}));
    CHECK(f.overlay->push(platform::TextInputEvent{platform::Commit{"bc"}}));
    f.frame();
    f.frame();
    CHECK(std::string(f.name.data()) == "abc");
    CHECK(
        f.overlay->push(platform::KeyEvent{.key = platform::KeyCode::Backspace, .pressed = true}));
    f.frame();
    CHECK_FALSE(
        f.overlay->push(platform::KeyEvent{.key = platform::KeyCode::Backspace, .pressed = false}));
    f.frame();
    CHECK(std::string(f.name.data()) == "ab");
    f.overlay->push(platform::KeyEvent{.key = platform::KeyCode::Escape, .pressed = true});
    f.frame();
    f.frame();
    const auto off = f.overlay->takeTextInputState();
    CHECK((off.has_value() && !off->enabled));
}

TEST_CASE("Debug overlay re-renders its glyphs when the content scale changes") {
    OverlayFixture f;
    f.frame();
    const int small = brightest(f.frame(), 16, 40, 216, 166);
    f.frame(true, 2.0);
    const auto large = f.frame(true, 2.0);
    CHECK(small > 200);
    CHECK(brightest(large, 16, 60, 216, 166) > 200);
}

} // namespace kagami::test

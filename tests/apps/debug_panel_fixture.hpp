// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "debug_panel.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace kagami::test {

/// The debug panel of Mirror-0 with the numbers of a made-up frame.
struct DebugPanelFixture {
    mirror0::DebugPanel panel;
    platform::ResizeEvent viewport{800, 700, 1.0};
    renderer::GpuStats stats;
    bool shown = false; ///< By the last frame.

    DebugPanelFixture(const render_2d::FontLibrary& fonts, std::span<const render_2d::FontId> chain,
                      render_2d::FontId numbers)
        : panel(fonts, chain, numbers) {
        constexpr std::array<std::string_view, 8> kPasses{
            "visibility", "restir_di", "restir_gi",  "specular_trace",
            "denoise",    "taau",      "fog_inject", "tonemap"};
        std::uint64_t ticks = 0;
        for (const std::string_view name : kPasses) {
            const std::uint64_t begin = ticks;
            ticks += 40'000 + (name.size() * 31'000);
            stats.passes.push_back({.name = name, .begin = begin, .end = ticks});
        }
        for (auto& category : stats.memory.categories) {
            category = {.used = 300ULL << 20U, .budget = 1ULL << 30U};
        }
        stats.triangles = 1'234'567;
        stats.internalExtent = {.width = 2560, .height = 1440};
        stats.ev100 = 9.5F;
        stats.textures = {.residentBytes = 900ULL << 20U, .wantedBytes = 1ULL << 30U, .missing = 3};
    }
    [[nodiscard]] render_2d::UiTree& shownTree() { return panel.tree(); }
    void frame(float seconds = 0.008F) { shown = panel.update(stats, 10.0, viewport, seconds); }
    bool key(platform::KeyCode code, bool pressed = true) {
        return panel.route(platform::KeyEvent{.key = code, .pressed = pressed});
    }
    /// As F3 does, with the frames that the table takes to know its size.
    void toggle() {
        REQUIRE(key(platform::KeyCode::F3));
        REQUIRE(key(platform::KeyCode::F3, false));
        for (int i = 0; i < 3; ++i) {
            frame();
        }
    }
    bool move(double x, double y) { return panel.route(platform::MouseMoveEvent{x, y}); }
    bool button(bool down) {
        return panel.route(platform::MouseButtonEvent{platform::MouseButton::Left, down});
    }
    [[nodiscard]] render_2d::UiRect rect(std::string_view id) {
        const auto found = panel.tree().rect(panel.tree().find(id));
        REQUIRE_MESSAGE(found.has_value(), id);
        return found.value_or(render_2d::UiRect{});
    }
    void click(std::string_view id) {
        const auto at = rect(id);
        move(at.x + (at.width / 2.0), at.y + (at.height / 2.0));
        CHECK(button(true));
        CHECK(button(false));
        frame();
        frame();
    }
};

} // namespace kagami::test

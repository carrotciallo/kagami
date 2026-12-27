// SPDX-License-Identifier: Apache-2.0
#include "fake_compositor.hpp"
#include "linux/wayland_window.hpp"
#include "scratch_dir.hpp"

#include <kagami/render_2d/ui.hpp>

#include <doctest/doctest.h>
#include <text-input-unstable-v3-server-protocol.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

using kagami::platform::detail::WaylandWindow;
using kagami::test::Compositor;
using kagami::test::Description;
using kagami::test::drain;

TEST_CASE("Wayland ends interactive resize even when the extent stays the same") {
    Compositor compositor(1, Description::Parametric);
    auto window = WaylandWindow::create({});
    REQUIRE(window.has_value());
    drain(**window);
    CHECK_FALSE((*window)->interactivelyResizing());
    const auto extent = (*window)->framebufferExtent();

    compositor.resizeState(true);
    drain(**window);
    CHECK((*window)->interactivelyResizing());
    CHECK((*window)->framebufferExtent() == extent);

    compositor.resizeState(false);
    drain(**window);
    CHECK_FALSE((*window)->interactivelyResizing());
    CHECK((*window)->framebufferExtent() == extent);
}

TEST_CASE("Wayland display feedback is read-only and supports protocol v1 and v2") {
    for (const auto version : {1U, 2U}) {
        Compositor compositor(version, Description::Parametric);
        auto window = WaylandWindow::create({});
        REQUIRE(window.has_value());
        drain(**window);
        auto color = (*window)->displayColorInfo();
        CHECK(color.source == kagami::platform::DisplayColorSource::Wayland);
        CHECK(color.peakNits == 1200);
        CHECK(color.minNits == doctest::Approx(0.005));
        CHECK(color.referenceNits == 203);
        REQUIRE(color.primaries.has_value());
        if (color.primaries) {
            CHECK(color.primaries->red.x == doctest::Approx(0.68));
        }
        CHECK(color.primaries->white.y == doctest::Approx(0.329));
        CHECK(compositor.queries() == 1);
        CHECK(compositor.parametricQueries() == 1);
        std::vector<kagami::platform::WindowEvent> events;
        REQUIRE((*window)->pollEvents(events).has_value());
        CHECK(std::count_if(events.begin(), events.end(), [](const auto& event) {
                  return std::holds_alternative<kagami::platform::DisplayColorChanged>(
                      event.payload);
              }) == 1);
        compositor.changePreferred();
        // Synchronize with the server's wakeup before requesting the updated information.
        for (int i = 0; i < 10 && (*window)->displayColorInfo().peakNits != 600; ++i) {
            drain(**window);
        }
        CHECK((*window)->displayColorInfo().peakNits == 600);
        CHECK(compositor.queries() == 2);
        CHECK(compositor.forbiddenRequests() == 0);
    }
}

TEST_CASE("Wayland failed and ICC-only descriptions retain the defaults") {
    for (const auto description : {Description::Failed, Description::Icc}) {
        // NOLINTNEXTLINE(misc-const-correctness): server callbacks mutate the live fixture
        Compositor compositor(2, description);
        auto window = WaylandWindow::create({});
        REQUIRE(window.has_value());
        drain(**window);
        const auto color = (*window)->displayColorInfo();
        CHECK(color.source == kagami::platform::DisplayColorSource::Default);
        CHECK(color.peakNits == kagami::platform::DisplayColorInfo{}.peakNits);
        CHECK_FALSE(color.primaries.has_value());
        CHECK(compositor.informationQueries() == (description == Description::Failed ? 0 : 1));
        CHECK(compositor.parametricQueries() == (description == Description::Icc ? 0 : 1));
        CHECK(compositor.forbiddenRequests() == 0);
    }
}

TEST_CASE("Wayland encoding luminance is a fallback only for non-PQ descriptions") {
    for (const auto description : {Description::PqContainer, Description::Sdr}) {
        // NOLINTNEXTLINE(misc-const-correctness): server callbacks mutate the live fixture
        Compositor compositor(2, description);
        auto window = WaylandWindow::create({});
        REQUIRE(window.has_value());
        drain(**window);
        CHECK((*window)->displayColorInfo().peakNits ==
              (description == Description::Sdr ? 250
                                               : kagami::platform::DisplayColorInfo{}.peakNits));
        CHECK(compositor.forbiddenRequests() == 0);
    }
}

TEST_CASE("Wayland failed refresh retains the last good display information") {
    for (const auto version : {1U, 2U}) {
        Compositor compositor(version, Description::FailedRefresh);
        auto window = WaylandWindow::create({});
        REQUIRE(window.has_value());
        drain(**window);
        REQUIRE((*window)->displayColorInfo().peakNits == 1200);
        std::vector<kagami::platform::WindowEvent> events;
        REQUIRE((*window)->pollEvents(events).has_value());
        compositor.changePreferred();
        for (int i = 0; i < 10; ++i) {
            drain(**window);
        }
        CHECK(compositor.queries() == 2);
        CHECK(compositor.informationQueries() == 1);
        const auto color = (*window)->displayColorInfo();
        CHECK(color.peakNits == 1200);
        CHECK(color.minNits == doctest::Approx(0.005));
        CHECK(color.referenceNits == 203);
        CHECK(color.source == kagami::platform::DisplayColorSource::Wayland);
        REQUIRE(color.primaries.has_value());
        if (color.primaries) {
            CHECK(color.primaries->red.x == doctest::Approx(0.68));
        }
        events.clear();
        REQUIRE((*window)->pollEvents(events).has_value());
        CHECK(std::ranges::none_of(events, [](const auto& event) {
            return std::holds_alternative<kagami::platform::DisplayColorChanged>(event.payload);
        }));
        CHECK(compositor.forbiddenRequests() == 0);
    }
}

TEST_CASE("Wayland text input batches events and resumes output only at the matching serial") {
    using namespace kagami::platform;
    using Action = Compositor::ImeAction;
    Compositor compositor(1, Description::Parametric, true);
    auto window = WaylandWindow::create({});
    REQUIRE(window.has_value());
    drain(**window);
    CHECK((*window)->contentScale() == 2.0);

    TextInputState state{.enabled = true,
                         .cursorRect = {12, 16, 8, 20},
                         .purpose = TextInputPurpose::Number,
                         .surroundingText = {},
                         .caret = 3000};
    for (int i = 0; i < 2000; ++i) {
        state.surroundingText += "字";
    }
    (*window)->setTextInput(state);
    drain(**window);
    CHECK(compositor.imeState().commits == 0);

    compositor.sendIme(Action::Enter);
    drain(**window);
    const auto initial = compositor.imeState();
    CHECK(initial.enables == 1);
    CHECK(initial.commits == 1);
    CHECK(initial.purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NUMBER);
    CHECK((initial.rect == std::array<std::int32_t, 4>{6, 8, 4, 10}));
    CHECK(initial.text.size() == 3999);
    CHECK(initial.text.starts_with("字"));
    CHECK(initial.text.ends_with("字"));
    CHECK(initial.caret == 1998);

    std::vector<WindowEvent> events;
    const auto pollIme = [&] {
        drain(**window);
        events.clear();
        REQUIRE((*window)->pollEvents(events).has_value());
        std::vector<TextInputEvent> result;
        for (const auto& event : events) {
            if (const auto* text = std::get_if<TextInputEvent>(&event.payload)) {
                result.push_back(*text);
            }
        }
        return result;
    };
    compositor.sendIme(Action::Batch);
    CHECK(pollIme().empty());

    compositor.sendIme(Action::StaleDone);
    const auto edits = pollIme();
    REQUIRE(edits.size() == 3);
    const auto* deletion = std::get_if<DeleteSurrounding>(&edits[0].change);
    REQUIRE(deletion != nullptr);
    CHECK(deletion->beforeBytes == 3);
    CHECK(deletion->afterBytes == 3);
    const auto* commit = std::get_if<Commit>(&edits[1].change);
    REQUIRE(commit != nullptr);
    CHECK(commit->utf8 == "中文输入");
    const auto* preedit = std::get_if<Preedit>(&edits[2].change);
    REQUIRE(preedit != nullptr);
    CHECK(preedit->utf8 == "候");
    CHECK(preedit->cursorBegin == 0);
    CHECK(preedit->cursorEnd == 3);

    state.cursorRect.x = 20;
    (*window)->setTextInput(state);
    state.cursorRect.x = 24;
    (*window)->setTextInput(state);
    drain(**window);
    CHECK(compositor.imeState().commits == 1);
    compositor.sendIme(Action::MatchedDone);
    const auto cleared = pollIme();
    REQUIRE(cleared.size() == 1);
    const auto* empty = std::get_if<Preedit>(&cleared[0].change);
    REQUIRE(empty != nullptr);
    CHECK(empty->utf8.empty());
    CHECK(empty->cursorBegin == -1);
    CHECK(empty->cursorEnd == -1);
    CHECK(compositor.imeState().commits == 2);
    CHECK(compositor.imeState().rect[0] == 12);

    state.purpose = TextInputPurpose::Password;
    (*window)->setTextInput(state);
    drain(**window);
    CHECK(compositor.imeState().commits == 3);
    CHECK(compositor.imeState().text.empty());
    compositor.sendIme(Action::Leave);
    drain(**window);
    CHECK(compositor.imeState().disables == 1);
    CHECK(compositor.imeState().commits == 4);

    compositor.sendIme(Action::Enter);
    drain(**window);
    CHECK(compositor.imeState().enables == 2);
    state.enabled = false;
    (*window)->setTextInput(state);
    drain(**window);
    CHECK(compositor.imeState().disables == 2);
    CHECK(compositor.imeState().commits == 6);
}

TEST_CASE("Wayland keyboard repeats held keys and composes dead keys") {
    using namespace kagami::platform;
    constexpr std::uint32_t kKeyE = 18;
    constexpr std::uint32_t kKeyApostrophe = 40; // dead_acute in us(intl)
    constexpr std::uint32_t kKeyLeftShift = 42;
    const kagami::test::ScratchDir scratch("wayland-compose");
    const auto compose = scratch.path() / "Compose";
    std::ofstream(compose) << "<dead_acute> <e> : \"\u00e9\" eacute\n";
    // NOLINTNEXTLINE(concurrency-mt-unsafe): no server thread exists yet
    REQUIRE(setenv("XCOMPOSEFILE", compose.c_str(), 1) == 0);
    Compositor compositor(1, Description::Parametric, true);
    auto window = WaylandWindow::create({});
    REQUIRE(window.has_value());
    drain(**window);
    compositor.focusKeyboard();

    int presses = 0;
    int repeats = 0;
    std::string text;
    const auto poll = [&] {
        std::vector<WindowEvent> events;
        drain(**window);
        REQUIRE((*window)->pollEvents(events).has_value());
        for (const WindowEvent& event : events) {
            if (const auto* key = std::get_if<KeyEvent>(&event.payload)) {
                presses += key->pressed ? 1 : 0;
            } else if (const auto* repeat = std::get_if<KeyRepeatEvent>(&event.payload)) {
                CHECK(repeat->key == KeyCode::E);
                ++repeats;
            } else if (const auto* typed = std::get_if<TextEvent>(&event.payload)) {
                text += typed->utf8.data();
            }
        }
    };
    const auto pollFor = [&](std::chrono::milliseconds time) {
        const auto end = std::chrono::steady_clock::now() + time;
        while (std::chrono::steady_clock::now() < end) {
            poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    compositor.sendKey(kKeyE, true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (repeats < 3 && std::chrono::steady_clock::now() < deadline) {
        poll();
    }
    CHECK(presses == 1);
    REQUIRE(repeats >= 3);
    CHECK(text == std::string(static_cast<std::size_t>(repeats) + 1, 'e'));

    // The release ends it, and a modifier never repeats.
    compositor.sendKey(kKeyE, false);
    compositor.sendKey(kKeyLeftShift, true);
    compositor.sendKey(kKeyLeftShift, false);
    poll();
    const int before = repeats;
    pollFor(std::chrono::milliseconds(80));
    CHECK(repeats == before);

    // So does the loss of focus.
    compositor.sendKey(kKeyE, true);
    compositor.leaveKeyboard();
    poll();
    pollFor(std::chrono::milliseconds(80));
    CHECK(repeats == before);

    compositor.focusKeyboard();
    text.clear();
    for (const std::uint32_t key : {kKeyApostrophe, kKeyE}) {
        compositor.sendKey(key, true);
        compositor.sendKey(key, false);
    }
    poll();
    CHECK(text == "\u00e9");
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the server thread never reads the environment
    unsetenv("XCOMPOSEFILE");
}

TEST_CASE("Wayland input method edits a UI text field and settles") {
    using namespace kagami::platform;
    using kagami::render_2d::UiKind;
    using Action = Compositor::ImeAction;
    Compositor compositor(1, Description::Parametric, true);
    auto window = WaylandWindow::create({});
    REQUIRE(window.has_value());
    drain(**window);

    std::ifstream file(std::filesystem::path(KAGAMI_FONT_DIR) / "NotoSansSC-Regular.otf",
                       std::ios::binary);
    const std::vector<char> bytes{std::istreambuf_iterator<char>(file), {}};
    kagami::render_2d::FontLibrary fonts;
    const std::array chain{fonts.addFont(std::as_bytes(std::span(bytes))).value()};
    kagami::render_2d::UiTree tree(fonts, chain, 4);
    const auto root = tree.add({}, {.id = "root"}).value();
    const auto field =
        tree.add(root, {.kind = UiKind::TextField, .id = "name", .width = 300, .height = 40})
            .value();
    tree.layout({1280, 960, 2.0});
    CHECK(tree.route(KeyEvent{.key = KeyCode::Tab, .pressed = true}));
    CHECK(tree.route(TextInputEvent{Commit{"你好"}}));

    // The frame loop of an app: events to the tree, then its text state back to the window.
    const auto frame = [&] {
        drain(**window);
        std::vector<WindowEvent> events;
        REQUIRE((*window)->pollEvents(events).has_value());
        for (const auto& event : events) {
            tree.route(event.payload);
        }
        tree.layout({1280, 960, 2.0});
        if (const auto state = tree.takeTextInputState()) {
            (*window)->setTextInput(*state);
        }
        drain(**window);
    };
    compositor.sendIme(Action::Enter);
    frame();
    CHECK(compositor.imeState().text == "你好");
    CHECK(compositor.imeState().caret == 6);

    compositor.sendIme(Action::Batch);
    compositor.sendIme(Action::MatchedDone);
    frame();
    CHECK(tree.describe(field)->text == "你中文输入");
    CHECK(compositor.imeState().text == "你中文输入"); // Without the preedit.
    CHECK(compositor.imeState().caret == 15);
    compositor.sendIme(Action::MatchedDone); // Ends the composition.
    frame();

    // An input method that answers every commit with an empty `done` must not get another commit.
    const auto settled = compositor.imeState().commits;
    for (int i = 0; i < 4; ++i) {
        compositor.sendIme(Action::MatchedDone);
        frame();
    }
    CHECK(compositor.imeState().commits == settled);
    CHECK(tree.describe(field)->text == "你中文输入");
}

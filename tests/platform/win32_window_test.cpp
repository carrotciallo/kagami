// SPDX-License-Identifier: Apache-2.0
// Win32 window backend against a real window. Native Windows runs this directly; the
// mingw-cross preset runs it under Wine on a private headless Wayland compositor.
#include "win32/win32_display_color.hpp"
#include "win32/win32_ime.hpp"

#include <kagami/platform/input.hpp>
#include <kagami/platform/window.hpp>

#include <doctest/doctest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using kagami::platform::Window;
using kagami::platform::WindowBackend;
using kagami::platform::WindowDesc;
using kagami::platform::WindowEvent;

std::unique_ptr<Window> makeWindow(std::string_view title) {
    auto window = Window::create(WindowDesc{.title = title,
                                            .appId = "dev.kagami.platform-test",
                                            .width = 320,
                                            .height = 200,
                                            .backend = WindowBackend::Auto});
    if (!window) {
        FAIL(window.error().message);
    }
    return std::move(*window);
}

} // namespace

TEST_CASE("Win32 window reports its backend, extent, scale and native handle") {
    auto window = makeWindow("kagami win32 test");
    CHECK((window->backend() == WindowBackend::Win32));
    const auto extent = window->framebufferExtent();
    CHECK(extent.width > 0);
    CHECK(extent.height > 0);
    CHECK(window->contentScale() > 0.0);
    const auto handle = window->nativeHandle();
    CHECK((handle.backend == WindowBackend::Win32));
    CHECK(handle.display != nullptr);
    REQUIRE(handle.surface != nullptr);
    CHECK(IsWindow(static_cast<HWND>(handle.surface)) != FALSE);

    std::vector<WindowEvent> events;
    REQUIRE(window->pollEvents(events).has_value());
    const bool sawResize = std::ranges::any_of(events, [](const WindowEvent& event) {
        return std::holds_alternative<kagami::platform::ResizeEvent>(event.payload);
    });
    CHECK(sawResize);
}

TEST_CASE("Win32 display color comes from an HDR monitor only") {
    using kagami::platform::DisplayColorInfo;
    using kagami::platform::DisplayColorSource;
    using kagami::platform::detail::toDisplayColor;
    DXGI_OUTPUT_DESC1 output{};
    output.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    output.MinLuminance = 0.25F;
    output.MaxLuminance = 1200.0F;
    output.MaxFullFrameLuminance = 600.0F;
    auto color = toDisplayColor(output);
    CHECK((color.source == DisplayColorSource::Dxgi));
    CHECK(color.peakNits == 1200.0);
    CHECK(color.minNits == 0.25);
    CHECK_FALSE(color.primaries.has_value());

    output.RedPrimary[0] = 0.6875F;
    output.RedPrimary[1] = 0.3125F;
    output.GreenPrimary[0] = 0.25F;
    output.GreenPrimary[1] = 0.6875F;
    output.BluePrimary[0] = 0.15625F;
    output.BluePrimary[1] = 0.0625F;
    output.WhitePoint[0] = 0.3125F;
    output.WhitePoint[1] = 0.328125F;
    color = toDisplayColor(output);
    REQUIRE(color.primaries.has_value());
    CHECK(color.primaries->red.x == 0.6875);
    CHECK(color.primaries->white.y == 0.328125);

    output.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    CHECK((toDisplayColor(output) == DisplayColorInfo{}));
    output.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    output.MaxLuminance = 0.0F;
    CHECK((toDisplayColor(output) == DisplayColorInfo{}));
}

TEST_CASE("Win32 window reports the color of its monitor") {
    auto window = makeWindow("kagami display color");
    const auto color = window->displayColorInfo();
    MESSAGE("peak ", color.peakNits, " nits, min ", color.minNits, ", primaries ",
            color.primaries.has_value(), ", source ", static_cast<int>(color.source));
    CHECK(color.peakNits > 0.0);
    CHECK(color.peakNits > color.minNits);
}

TEST_CASE("Win32 window title round-trips UTF-8 through UTF-16") {
    // U+93E1 (CJK) and U+1F98A (outside the BMP, a surrogate pair in UTF-16).
    auto window = makeWindow("kagami \xE9\x8F\xA1 \xF0\x9F\xA6\x8A");
    const auto hwnd = static_cast<HWND>(window->nativeHandle().surface);
    std::array<wchar_t, 64> title{};
    const int length = GetWindowTextW(hwnd, title.data(), static_cast<int>(title.size()));
    const std::wstring_view expected = L"kagami 鏡 \U0001F98A";
    CHECK(std::wstring_view(title.data(), static_cast<std::size_t>(length)) == expected);
}

TEST_CASE("Win32 window covers its monitor and returns to its place") {
    auto window = makeWindow("kagami win32 fullscreen test");
    const auto hwnd = static_cast<HWND>(window->nativeHandle().surface);
    const auto windowed = window->framebufferExtent();
    RECT before{};
    REQUIRE(GetWindowRect(hwnd, &before) != FALSE);
    window->setFullscreen(true);
    std::vector<WindowEvent> events;
    REQUIRE(window->pollEvents(events).has_value());
    CHECK(window->fullscreen());
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    REQUIRE(GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor) != FALSE);
    CHECK(window->framebufferExtent().width ==
          static_cast<std::uint32_t>(monitor.rcMonitor.right - monitor.rcMonitor.left));
    CHECK(window->framebufferExtent().height ==
          static_cast<std::uint32_t>(monitor.rcMonitor.bottom - monitor.rcMonitor.top));

    window->setFullscreen(false);
    REQUIRE(window->pollEvents(events).has_value());
    CHECK_FALSE(window->fullscreen());
    CHECK((window->framebufferExtent() == windowed));
    RECT after{};
    REQUIRE(GetWindowRect(hwnd, &after) != FALSE);
    CHECK(EqualRect(&before, &after) != FALSE);
}

TEST_CASE("Win32 window holds the mouse until its last button is up and reports key repeats") {
    auto window = makeWindow("kagami win32 capture test");
    const auto hwnd = static_cast<HWND>(window->nativeHandle().surface);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, 0);
    CHECK(GetCapture() == hwnd);
    SendMessageW(hwnd, WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, 0);
    SendMessageW(hwnd, WM_LBUTTONUP, MK_RBUTTON, 0);
    CHECK(GetCapture() == hwnd);
    SendMessageW(hwnd, WM_RBUTTONUP, 0, 0);
    CHECK(GetCapture() == nullptr);

    std::vector<WindowEvent> events;
    REQUIRE(window->pollEvents(events).has_value());
    events.clear();
    constexpr LPARAM kBackspace = LPARAM{0x0E} << 16;
    constexpr LPARAM kWasDown = LPARAM{1} << 30;
    SendMessageW(hwnd, WM_KEYDOWN, VK_BACK, kBackspace);
    SendMessageW(hwnd, WM_KEYDOWN, VK_BACK, kBackspace | kWasDown);
    REQUIRE(window->pollEvents(events).has_value());
    const auto count = [&events]<typename E>(E /*tag*/) {
        return std::ranges::count_if(events, [](const WindowEvent& event) {
            const auto* key = std::get_if<E>(&event.payload);
            return key != nullptr && key->key == kagami::platform::KeyCode::Backspace;
        });
    };
    CHECK(count(kagami::platform::KeyEvent{}) == 1);
    CHECK(count(kagami::platform::KeyRepeatEvent{}) == 1);
}

TEST_CASE("Win32 pointer lock request and release leave the cursor free") {
    auto window = makeWindow("kagami win32 lock test");
    REQUIRE(window->setPointerLocked(true).has_value());
    std::vector<WindowEvent> events;
    REQUIRE(window->pollEvents(events).has_value());
    // Activation needs keyboard focus, which an unattended run cannot guarantee.
    MESSAGE("lock active after request: ", window->pointerLocked());
    REQUIRE(window->setPointerLocked(false).has_value());
    CHECK_FALSE(window->pointerLocked());
    RECT clip{};
    REQUIRE(GetClipCursor(&clip) != FALSE);
    const RECT desktop{GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                       GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN),
                       GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
    CHECK(clip.left <= desktop.left);
    CHECK(clip.top <= desktop.top);
    CHECK(clip.right >= desktop.right);
    CHECK(clip.bottom >= desktop.bottom);
}

namespace {

LONG WINAPI mockComposition(HIMC, DWORD index, LPVOID destination, DWORD capacity) {
    if (index == GCS_CURSORPOS) {
        return 3; // CJK + one UTF-16 surrogate pair = 7 UTF-8 bytes.
    }
    const std::wstring_view text = index == GCS_RESULTSTR ? L"中文输入" : L"候🦊補";
    const auto bytes = static_cast<DWORD>(text.size() * sizeof(wchar_t));
    if (destination != nullptr && capacity >= bytes) {
        std::memcpy(destination, text.data(), bytes);
    }
    return static_cast<LONG>(bytes);
}

struct MockImeReader {
    MockImeReader()
        : old(kagami::platform::detail::setCompositionStringReaderForTest(mockComposition)) {}
    ~MockImeReader() { kagami::platform::detail::setCompositionStringReaderForTest(old); }
    MockImeReader(const MockImeReader&) = delete;
    MockImeReader& operator=(const MockImeReader&) = delete;
    MockImeReader(MockImeReader&&) = delete;
    MockImeReader& operator=(MockImeReader&&) = delete;
    kagami::platform::detail::CompositionStringReader old;
};

} // namespace

TEST_CASE("Win32 IME commits once and reports preedit cursors as UTF-8 bytes") {
    using namespace kagami::platform;
    const MockImeReader reader;
    auto window = makeWindow("kagami win32 IME test");
    TextInputState state;
    state.enabled = true;
    state.cursorRect = {12, 16, 8, 20};
    window->setTextInput(state);
    const auto hwnd = static_cast<HWND>(window->nativeHandle().surface);
    CHECK(SendMessageW(hwnd, WM_IME_STARTCOMPOSITION, 0, 0) == 0);
    CHECK(SendMessageW(hwnd, WM_IME_COMPOSITION, 0, GCS_RESULTSTR | GCS_COMPSTR) == 0);
    CHECK(SendMessageW(hwnd, WM_IME_CHAR, L'中', 0) == 0);
    CHECK(SendMessageW(hwnd, WM_IME_ENDCOMPOSITION, 0, 0) == 0);

    std::vector<WindowEvent> events;
    REQUIRE(window->pollEvents(events).has_value());
    std::vector<TextInputEvent> changes;
    for (const auto& event : events) {
        CHECK_FALSE(std::holds_alternative<TextEvent>(event.payload));
        if (const auto* change = std::get_if<TextInputEvent>(&event.payload)) {
            changes.push_back(*change);
        }
    }
    REQUIRE(changes.size() == 3);
    const auto* result = std::get_if<Commit>(&changes[0].change);
    REQUIRE(result != nullptr);
    CHECK(result->utf8 == "中文输入");
    const auto* preedit = std::get_if<Preedit>(&changes[1].change);
    REQUIRE(preedit != nullptr);
    CHECK(preedit->utf8 == "候🦊補");
    CHECK(preedit->cursorBegin == 7);
    CHECK(preedit->cursorEnd == 7);
    const auto* cleared = std::get_if<Preedit>(&changes[2].change);
    REQUIRE(cleared != nullptr);
    CHECK(cleared->utf8.empty());
    CHECK(cleared->cursorBegin == -1);

    events.clear();
    CHECK(SendMessageW(hwnd, WM_CHAR, L'a', 0) == 0);
    REQUIRE(window->pollEvents(events).has_value());
    CHECK(std::ranges::count_if(events, [](const auto& event) {
              const auto* text = std::get_if<TextEvent>(&event.payload);
              return text != nullptr && text->utf8[0] == 'a';
          }) == 1);
}

TEST_CASE("Win32 password fields take typed characters and no composition") {
    using namespace kagami::platform;
    const MockImeReader reader;
    auto window = makeWindow("kagami win32 password test");
    window->setTextInput({.enabled = true,
                          .cursorRect = {},
                          .purpose = TextInputPurpose::Password,
                          .surroundingText = {},
                          .caret = 0});
    const auto hwnd = static_cast<HWND>(window->nativeHandle().surface);
    CHECK(SendMessageW(hwnd, WM_IME_STARTCOMPOSITION, 0, 0) == 0);
    CHECK(SendMessageW(hwnd, WM_IME_COMPOSITION, 0, GCS_RESULTSTR | GCS_COMPSTR) == 0);
    CHECK(SendMessageW(hwnd, WM_IME_ENDCOMPOSITION, 0, 0) == 0);
    CHECK(SendMessageW(hwnd, WM_CHAR, L'a', 0) == 0);

    std::vector<WindowEvent> events;
    REQUIRE(window->pollEvents(events).has_value());
    CHECK(std::ranges::none_of(events, [](const auto& event) {
        return std::holds_alternative<TextInputEvent>(event.payload);
    }));
    CHECK(std::ranges::count_if(events, [](const auto& event) {
              return std::holds_alternative<TextEvent>(event.payload);
          }) == 1);
}

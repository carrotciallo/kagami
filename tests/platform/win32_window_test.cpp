// SPDX-License-Identifier: Apache-2.0
// Win32 window backend against a real window. Native Windows runs this directly; the
// mingw-cross preset runs it under Wine on a private headless Wayland compositor.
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

TEST_CASE("Win32 window title round-trips UTF-8 through UTF-16") {
    // U+93E1 (CJK) and U+1F98A (outside the BMP, a surrogate pair in UTF-16).
    auto window = makeWindow("kagami \xE9\x8F\xA1 \xF0\x9F\xA6\x8A");
    const auto hwnd = static_cast<HWND>(window->nativeHandle().surface);
    std::array<wchar_t, 64> title{};
    const int length = GetWindowTextW(hwnd, title.data(), static_cast<int>(title.size()));
    const std::wstring_view expected = L"kagami 鏡 \U0001F98A";
    CHECK(std::wstring_view(title.data(), static_cast<std::size_t>(length)) == expected);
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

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
#include <msctf.h>
#include <windows.h>
// After the header that defines the types they use.
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <ostream> // doctest prints string_view with it
#include <string>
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

TEST_CASE("Win32 keys carry the label of the layout, and presses are counted") {
    using namespace kagami::platform;
    auto window = makeWindow("kagami win32 label test");
    const auto hwnd = static_cast<HWND>(window->nativeHandle().surface);
    std::vector<WindowEvent> events;
    REQUIRE(window->pollEvents(events).has_value());
    events.clear();
    // The key at the place of Y, on a German keyboard and on a US one, and a key without a
    // character.
    SendMessageW(hwnd, WM_KEYDOWN, 'Z', LPARAM{0x15} << 16);
    SendMessageW(hwnd, WM_KEYDOWN, 'Y', LPARAM{0x15} << 16);
    SendMessageW(hwnd, WM_KEYDOWN, VK_F4, LPARAM{0x3E} << 16);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, 0);
    SendMessageW(hwnd, WM_LBUTTONUP, 0, 0);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, 0);
    SendMessageW(hwnd, WM_LBUTTONUP, 0, 0);
    REQUIRE(window->pollEvents(events).has_value());
    std::vector<std::pair<KeyCode, KeyCode>> keys;
    std::vector<int> clicks;
    for (const auto& event : events) {
        if (const auto* key = std::get_if<KeyEvent>(&event.payload)) {
            keys.emplace_back(key->key, key->label);
        }
        const auto* button = std::get_if<MouseButtonEvent>(&event.payload);
        if (button != nullptr && button->pressed) {
            clicks.push_back(button->clicks);
        }
    }
    REQUIRE(keys.size() == 3);
    CHECK((keys[0] == std::pair{KeyCode::Y, KeyCode::Z}));
    CHECK((keys[1] == std::pair{KeyCode::Y, KeyCode::Y}));
    CHECK((keys[2] == std::pair{KeyCode::F4, KeyCode::F4}));
    CHECK((clicks == std::vector{1, 2}));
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

TEST_CASE("Win32 keys that an input method took are no key presses") {
    using namespace kagami::platform;
    auto window = makeWindow("kagami win32 process key test");
    const auto hwnd = static_cast<HWND>(window->nativeHandle().surface);
    constexpr LPARAM kEnter = 0x1C << 16;
    SendMessageW(hwnd, WM_KEYDOWN, VK_PROCESSKEY, kEnter);
    SendMessageW(hwnd, WM_KEYUP, VK_RETURN, kEnter);
    std::vector<WindowEvent> events;
    REQUIRE(window->pollEvents(events).has_value());
    CHECK(std::ranges::none_of(events, [](const auto& event) {
        const auto* key = std::get_if<KeyEvent>(&event.payload);
        return key != nullptr && key->pressed;
    }));
}

namespace {

using Microsoft::WRL::ComPtr;

// COM interfaces have no virtual destructor by design; nothing deletes this one.
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
#endif
/// Runs `edit` as a text service does: with an edit cookie, while the document is locked.
class EditSession final : public ITfEditSession {
public:
    explicit EditSession(std::function<void(TfEditCookie)> edit) : edit_(std::move(edit)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override {
        if (id != __uuidof(IUnknown) && id != __uuidof(ITfEditSession)) {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        *object = static_cast<ITfEditSession*>(this);
        return S_OK;
    }
    // Lives on the stack of a synchronous edit.
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE DoEditSession(TfEditCookie cookie) override {
        try {
            edit_(cookie);
        } catch (...) {
            failure_ = std::current_exception(); // A failed REQUIRE must not unwind the framework.
        }
        return S_OK;
    }
    void rethrow() const {
        if (failure_) {
            std::rethrow_exception(failure_);
        }
    }

private:
    std::function<void(TfEditCookie)> edit_;
    std::exception_ptr failure_;
};

/// Text services learn here that somebody else ended their composition.
class CompositionSink final : public ITfCompositionSink {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override {
        if (id != __uuidof(IUnknown) && id != __uuidof(ITfCompositionSink)) {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        *object = static_cast<ITfCompositionSink*>(this);
        return S_OK;
    }
    // Outlives the compositions of its test.
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE OnCompositionTerminated(TfEditCookie, ITfComposition*) override {
        ++terminated;
        return S_OK;
    }

    int terminated = 0;
};
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

/// A text service on the thread of the window.
struct TextService {
    TextService() {
        REQUIRE(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)));
        REQUIRE(SUCCEEDED(CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER,
                                           IID_PPV_ARGS(&manager))));
        REQUIRE(SUCCEEDED(manager->Activate(&client)));
    }
    ~TextService() {
        manager->Deactivate();
        manager.Reset();
        CoUninitialize();
    }
    TextService(const TextService&) = delete;
    TextService& operator=(const TextService&) = delete;
    TextService(TextService&&) = delete;
    TextService& operator=(TextService&&) = delete;

    /// Of the document that has the focus of the framework; null if there is none.
    [[nodiscard]] ComPtr<ITfContext> focusedContext() const {
        ComPtr<ITfDocumentMgr> document;
        ComPtr<ITfContext> context;
        if (manager->GetFocus(&document) == S_OK && document) {
            document->GetTop(&context);
        }
        return context;
    }

    void edit(ITfContext& context, std::function<void(TfEditCookie)> change) const {
        EditSession session(std::move(change));
        HRESULT result = E_FAIL;
        const HRESULT requested =
            context.RequestEditSession(client, &session, TF_ES_SYNC | TF_ES_READWRITE, &result);
        session.rethrow();
        REQUIRE(SUCCEEDED(requested));
        REQUIRE(SUCCEEDED(result));
    }

    ComPtr<ITfThreadMgr> manager;
    TfClientId client = 0;
};

std::vector<kagami::platform::TextInputEvent> textChanges(Window& window) {
    std::vector<WindowEvent> events;
    REQUIRE(window.pollEvents(events).has_value());
    std::vector<kagami::platform::TextInputEvent> changes;
    for (const auto& event : events) {
        if (const auto* change = std::get_if<kagami::platform::TextInputEvent>(&event.payload)) {
            changes.push_back(*change);
        }
    }
    return changes;
}

void checkCommit(const kagami::platform::TextInputEvent& event, std::string_view text) {
    const auto* commit = std::get_if<kagami::platform::Commit>(&event.change);
    REQUIRE(commit != nullptr);
    CHECK(commit->utf8 == text);
}

void checkPreedit(const kagami::platform::TextInputEvent& event, std::string_view text,
                  int cursor) {
    const auto* preedit = std::get_if<kagami::platform::Preedit>(&event.change);
    REQUIRE(preedit != nullptr);
    CHECK(preedit->utf8 == text);
    CHECK(preedit->cursorBegin == cursor);
    CHECK(preedit->cursorEnd == cursor);
}

bool isWine() {
    return GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
}

/// The text services framework follows the window in front. While another process has it, SetFocus
/// still moves the keyboard focus of this thread, but the focus of the framework stays where it is.
void bringToFront(HWND window) {
    SetForegroundWindow(window);
    SetFocus(window);
    REQUIRE(GetForegroundWindow() == window);
    REQUIRE(GetFocus() == window);
}

const kagami::platform::TextInputState kTextField{
    .enabled = true, .cursorRect = {12, 16, 8, 20}, .surroundingText = {}};

} // namespace

TEST_CASE("Win32 text services edit the document of an active text field only") {
    using namespace kagami::platform;
    auto window = makeWindow("kagami win32 TSF test");
    const auto hwnd = static_cast<HWND>(window->nativeHandle().surface);
    // Any window that opens on the desktop during the test may come to the front.
    const auto setFocusedTextInput = [&](const TextInputState& state) {
        bringToFront(hwnd);
        window->setTextInput(state);
    };
    const TextService service;
    setFocusedTextInput(kTextField);
    const ComPtr<ITfContext> context = service.focusedContext();
    REQUIRE(context);

    // Text without a composition, as from the emoji panel or dictation.
    service.edit(*context.Get(), [&](TfEditCookie cookie) {
        ComPtr<ITfInsertAtSelection> insert;
        REQUIRE(SUCCEEDED(context.As(&insert)));
        ComPtr<ITfRange> range;
        CHECK(SUCCEEDED(insert->InsertTextAtSelection(cookie, TF_IAS_NO_DEFAULT_COMPOSITION,
                                                      L"候🦊", 3, &range)));
    });
    const auto changes = textChanges(*window);
    REQUIRE(changes.size() == 1);
    checkCommit(changes[0], "候🦊");

    // The candidate window goes to the text cursor, in screen coordinates.
    ComPtr<ITfContextView> view;
    if (const HRESULT result = context->GetActiveView(&view); FAILED(result)) {
        CHECK(isWine()); // Its framework has no views yet.
    } else {
        HWND viewWindow = nullptr;
        CHECK(SUCCEEDED(view->GetWnd(&viewWindow)));
        CHECK(viewWindow == hwnd);
        service.edit(*context.Get(), [&](TfEditCookie cookie) {
            ComPtr<ITfRange> start;
            REQUIRE(SUCCEEDED(context->GetStart(cookie, &start)));
            RECT rect{};
            BOOL clipped = TRUE;
            REQUIRE(SUCCEEDED(view->GetTextExt(cookie, start.Get(), &rect, &clipped)));
            POINT origin{12, 16};
            ClientToScreen(hwnd, &origin);
            CHECK(rect.left == origin.x);
            CHECK(rect.top == origin.y);
            CHECK(rect.right == origin.x + 8);
            CHECK(rect.bottom == origin.y + 20);
            CHECK(clipped == FALSE);
        });
    }

    TextInputState password = kTextField;
    password.purpose = TextInputPurpose::Password;
    setFocusedTextInput(password);
    CHECK(service.focusedContext() != context);
    setFocusedTextInput(kTextField);
    CHECK(service.focusedContext() == context);
    setFocusedTextInput({});
    CHECK(service.focusedContext() != context);

    // A change without the keyboard focus counts once the focus is back.
    setFocusedTextInput(kTextField);
    SetFocus(nullptr);
    window->setTextInput(password);
    bringToFront(hwnd);
    CHECK(service.focusedContext() != context);
    SetFocus(nullptr);
    window->setTextInput(kTextField);
    bringToFront(hwnd);
    CHECK(service.focusedContext() == context);
    CHECK(textChanges(*window).empty());
}

TEST_CASE("Win32 text services compose, commit in parts and are cut off") {
    using namespace kagami::platform;
    auto window = makeWindow("kagami win32 TSF composition test");
    bringToFront(static_cast<HWND>(window->nativeHandle().surface));
    const TextService service;
    window->setTextInput(kTextField);
    const ComPtr<ITfContext> context = service.focusedContext();
    REQUIRE(context);
    ComPtr<ITfContextComposition> compositions;
    if (FAILED(context.As(&compositions))) {
        REQUIRE(isWine()); // Its framework has no compositions yet.
        return;
    }

    CompositionSink sink; // Before its users: it has to outlive them.
    ComPtr<ITfComposition> composition;
    const auto compose = [&](const wchar_t* text, LONG length) {
        service.edit(*context.Get(), [&](TfEditCookie cookie) {
            ComPtr<ITfInsertAtSelection> insert;
            REQUIRE(SUCCEEDED(context.As(&insert)));
            ComPtr<ITfRange> range;
            REQUIRE(SUCCEEDED(
                insert->InsertTextAtSelection(cookie, TF_IAS_QUERYONLY, nullptr, 0, &range)));
            REQUIRE(compositions->StartComposition(cookie, range.Get(), &sink, &composition) ==
                    S_OK);
            REQUIRE(composition);
            CHECK(SUCCEEDED(range->SetText(cookie, 0, text, length)));
        });
    };
    compose(L"ni🦊hao", 7);
    auto changes = textChanges(*window);
    REQUIRE(changes.size() == 1);
    checkPreedit(changes[0], "ni🦊hao", 9);

    // The first part is final, the rest is still composed.
    service.edit(*context.Get(), [&](TfEditCookie cookie) {
        ComPtr<ITfRange> rest;
        REQUIRE(SUCCEEDED(composition->GetRange(&rest)));
        LONG moved = 0;
        REQUIRE(SUCCEEDED(rest->ShiftStart(cookie, 4, &moved, nullptr)));
        REQUIRE(moved == 4);
        CHECK(SUCCEEDED(composition->ShiftStart(cookie, rest.Get())));
    });
    changes = textChanges(*window);
    REQUIRE(changes.size() == 2);
    checkCommit(changes[0], "ni🦊");
    checkPreedit(changes[1], "hao", 3);

    service.edit(*context.Get(), [&](TfEditCookie cookie) {
        ComPtr<ITfRange> rest;
        REQUIRE(SUCCEEDED(composition->GetRange(&rest)));
        CHECK(SUCCEEDED(rest->SetText(cookie, 0, L"好", 1)));
        CHECK(SUCCEEDED(composition->EndComposition(cookie)));
    });
    changes = textChanges(*window);
    REQUIRE(changes.size() == 2);
    checkCommit(changes[0], "好");
    checkPreedit(changes[1], "", -1);

    // Losing the text field drops what is not committed.
    composition.Reset();
    compose(L"x", 1);
    REQUIRE(composition);
    window->setTextInput({});
    changes = textChanges(*window);
    REQUIRE(changes.size() == 2);
    checkPreedit(changes[0], "x", 1);
    checkPreedit(changes[1], "", -1);
    CHECK(sink.terminated == 1);

    // The next field starts with an empty document.
    composition.Reset();
    window->setTextInput(kTextField);
    compose(L"y", 1);
    changes = textChanges(*window);
    REQUIRE(changes.size() == 1);
    checkPreedit(changes[0], "y", 1);
}

TEST_CASE("Win32 window copies and pastes Unicode text with LF line ends") {
    auto window = makeWindow("kagami win32 clipboard test");
    const auto paste = [&] {
        std::vector<WindowEvent> events;
        REQUIRE(window->pollEvents(events).has_value());
        events.clear();
        window->requestPaste();
        REQUIRE(window->pollEvents(events).has_value());
        std::string text;
        for (const WindowEvent& event : events) {
            if (const auto* pasted = std::get_if<kagami::platform::PasteEvent>(&event.payload)) {
                text = pasted->utf8;
            }
        }
        return text;
    };
    window->setClipboard("\u4e2d\U0001F63A");
    CHECK(paste() == "\u4e2d\U0001F63A");
    window->setClipboard("one\r\ntwo\n");
    CHECK(paste() == "one\ntwo\n");
    REQUIRE(OpenClipboard(nullptr) != FALSE);
    EmptyClipboard();
    CloseClipboard();
    CHECK(paste().empty());
}

TEST_CASE("Win32 window reports dropped files") {
    auto window = makeWindow("kagami win32 drop test");
    constexpr std::wstring_view kFiles{L"C:\\a b\\\u706f.glb\0C:\\c\0\0", 19};
    constexpr std::size_t kBytes = kFiles.size() * sizeof(wchar_t);
    const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + kBytes);
    REQUIRE(memory != nullptr);
    auto* bytes = static_cast<std::byte*>(GlobalLock(memory));
    const DROPFILES header{
        .pFiles = sizeof(DROPFILES), .pt = {30, 40}, .fNC = FALSE, .fWide = TRUE};
    std::memcpy(bytes, &header, sizeof(header));
    std::memcpy(bytes + sizeof(header), kFiles.data(), kBytes);
    GlobalUnlock(memory);
    // WM_DROPFILES carries its handle in wParam; the window frees it.
    SendMessageW(static_cast<HWND>(window->nativeHandle().surface), WM_DROPFILES,
                 reinterpret_cast<WPARAM>(memory), 0);
    std::vector<WindowEvent> events;
    REQUIRE(window->pollEvents(events).has_value());
    const kagami::platform::FileDropEvent* drop = nullptr;
    for (const WindowEvent& event : events) {
        const auto* files = std::get_if<kagami::platform::FileDropEvent>(&event.payload);
        drop = files != nullptr ? files : drop;
    }
    REQUIRE(drop != nullptr);
    CHECK((drop->paths == std::vector<std::filesystem::path>{L"C:\\a b\\\u706f.glb", L"C:\\c"}));
    CHECK(drop->x == 30.0);
    CHECK(drop->y == 40.0);
}

TEST_CASE("Win32 window shows the shape of the pointer over its client area") {
    auto window = makeWindow("kagami win32 cursor test");
    auto* hwnd = static_cast<HWND>(window->nativeHandle().surface);
    auto* const textCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32513)); // IDC_IBEAM
    window->setCursor(kagami::platform::CursorShape::Text);
    CHECK(GetCursor() == textCursor);
    SetCursor(nullptr);
    CHECK(SendMessageW(hwnd, WM_SETCURSOR, 0, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE)) == TRUE);
    CHECK(GetCursor() == textCursor);
}

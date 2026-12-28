// SPDX-License-Identifier: Apache-2.0
// Win32 backend: per-monitor DPI v2, scancode-based keys, UTF-16 -> UTF-8 text, raw-input mouse
// deltas with a clipped, hidden cursor for pointer lock. Built in hosted CI; runs
// under Wine and Proton, not yet verified on Windows (roadmap Phase 10a).

// Wide-character Win32 API throughout; also makes resource macros such as IDC_ARROW LPCWSTR.
#ifndef UNICODE
#define UNICODE
#endif
#include "backends.hpp"
#include "win32_clipboard.hpp"
#include "win32_display_color.hpp"
#include "win32_ime.hpp"
#include "win32_text.hpp"
#include "win32_tsf.hpp"

#include <kagami/platform/system.hpp>

#include <windowsx.h>
// After the header that defines the types it uses.
#include <shellapi.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace kagami::platform::detail {

namespace {

constexpr wchar_t kWindowClass[] = L"KagamiWindow";
constexpr double kBaseDpi = 96.0;
constexpr std::uint64_t kNsPerMs = 1'000'000;
CompositionStringReader compositionReader = &ImmGetCompositionStringW;

std::optional<std::wstring> readComposition(HIMC context, DWORD index) {
    const LONG bytes = compositionReader(context, index, nullptr, 0);
    if (bytes < 0 || bytes % static_cast<LONG>(sizeof(wchar_t)) != 0) {
        return std::nullopt;
    }
    std::wstring result(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
    if (bytes > 0 &&
        compositionReader(context, index, result.data(), static_cast<DWORD>(bytes)) != bytes) {
        return std::nullopt;
    }
    return result;
}

HCURSOR systemCursor(CursorShape shape) {
    switch (shape) {
    case CursorShape::Arrow:
        return LoadCursorW(nullptr, IDC_ARROW);
    case CursorShape::Text:
        return LoadCursorW(nullptr, IDC_IBEAM);
    case CursorShape::ResizeHorizontal:
        return LoadCursorW(nullptr, IDC_SIZEWE);
    case CursorShape::ResizeVertical:
        return LoadCursorW(nullptr, IDC_SIZENS);
    case CursorShape::ResizeCorner:
        return LoadCursorW(nullptr, IDC_SIZENWSE);
    case CursorShape::NotAllowed:
        return LoadCursorW(nullptr, IDC_NO);
    }
    std::unreachable();
}

/// KeyEvent::label of a key and its virtual key code.
KeyCode labelOf(KeyCode physical, WPARAM virtualKey) {
    if (physical == KeyCode::Unknown || physical >= KeyCode::CapsLock) {
        return physical;
    }
    // The letter keys have Latin codes on every layout; MAPVK_VK_TO_CHAR marks dead keys.
    const bool letter = virtualKey >= 'A' && virtualKey <= 'Z';
    const auto character =
        letter ? static_cast<char32_t>(virtualKey)
               : static_cast<char32_t>(
                     MapVirtualKeyW(static_cast<UINT>(virtualKey), MAPVK_VK_TO_CHAR) & 0x7FFFFFFFU);
    const KeyCode label = keyCodeFromLabel(character);
    return label != KeyCode::Unknown ? label : physical;
}

/// Encodes one Unicode code point as UTF-8.
TextEvent encodeUtf8(char32_t cp) {
    TextEvent event;
    auto& out = event.utf8;
    if (cp < 0x80) {
        out[0] = static_cast<char>(cp);
    } else if (cp < 0x800) {
        out[0] = static_cast<char>(0xC0 | (cp >> 6));
        out[1] = static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out[0] = static_cast<char>(0xE0 | (cp >> 12));
        out[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out[2] = static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out[0] = static_cast<char>(0xF0 | (cp >> 18));
        out[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out[3] = static_cast<char>(0x80 | (cp & 0x3F));
    }
    return event;
}

class Win32Window final : public Window {
public:
    static Result<std::unique_ptr<Window>> create(const WindowDesc& desc) {
        // Process-wide; fails harmlessly if already set (e.g., by a manifest).
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
        windowClass.lpfnWndProc = &Win32Window::windowProc;
        windowClass.hInstance = instance;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.lpszClassName = kWindowClass;
        if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return makeError(ErrorCode::Platform, "RegisterClassExW failed");
        }

        std::unique_ptr<Win32Window> window(new Win32Window());
        window->instance_ = instance;
        const DWORD style = WS_OVERLAPPEDWINDOW;
        const UINT systemDpi = GetDpiForSystem();
        const int dpi = systemDpi != 0 ? static_cast<int>(systemDpi) : 96;
        const int width = static_cast<int>(std::clamp<std::uint32_t>(desc.width, 1, 32768));
        const int height = static_cast<int>(std::clamp<std::uint32_t>(desc.height, 1, 32768));
        RECT rect{0, 0, MulDiv(width, dpi, 96), MulDiv(height, dpi, 96)};
        AdjustWindowRectExForDpi(&rect, style, FALSE, 0, static_cast<UINT>(dpi));
        const std::wstring title = widen(desc.title);
        // hwnd_ and scale_ are initialised in WM_NCCREATE, before the synchronous creation
        // messages (WM_SIZE, WM_DPICHANGED) reach handle().
        if (CreateWindowExW(0, kWindowClass, title.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT,
                            rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
                            instance, window.get()) == nullptr) {
            window->hwnd_ = nullptr;
            return makeError(ErrorCode::Platform, "CreateWindowExW failed");
        }
        ImmAssociateContextEx(window->hwnd_, nullptr, 0);
        DragAcceptFiles(window->hwnd_, TRUE);
        ShowWindow(window->hwnd_, SW_SHOW);
        window->updateClientSize();
        window->updateDisplayColor();
        return std::unique_ptr<Window>(std::move(window));
    }

    Win32Window(const Win32Window&) = delete;
    Win32Window& operator=(const Win32Window&) = delete;
    Win32Window(Win32Window&&) = delete;
    Win32Window& operator=(Win32Window&&) = delete;

    ~Win32Window() override {
        if (hwnd_ != nullptr) {
            releaseLock();
            textServices_.reset();
            SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
            DestroyWindow(hwnd_);
        }
    }

    Result<void> pollEvents(std::vector<WindowEvent>& out) override {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != 0) {
            takeTextChanges(); // An input method may edit before the message that caused it.
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        takeTextChanges();
        updateDisplayColor();
        out.insert(out.end(), pending_.begin(), pending_.end());
        pending_.clear();
        return {};
    }

    [[nodiscard]] Extent framebufferExtent() const override { return extent_; }
    [[nodiscard]] double contentScale() const override { return scale_; }
    [[nodiscard]] NativeWindowHandle nativeHandle() const override {
        return NativeWindowHandle{
            .backend = WindowBackend::Win32, .display = instance_, .surface = hwnd_};
    }
    [[nodiscard]] WindowBackend backend() const override { return WindowBackend::Win32; }

    void setFullscreen(bool fullscreen) override {
        if (fullscreen == fullscreen_) {
            return;
        }
        if (fullscreen) {
            windowed_.length = sizeof(windowed_);
            GetWindowPlacement(hwnd_, &windowed_);
            fullscreen_ = true;
            SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            coverMonitor();
            return;
        }
        fullscreen_ = false;
        SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPlacement(hwnd_, &windowed_);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    [[nodiscard]] bool fullscreen() const override { return fullscreen_; }
    [[nodiscard]] DisplayColorInfo displayColorInfo() const override { return displayColor_; }

    void setTextInput(const TextInputState& state) override {
        // Passwords arrive through WM_CHAR and never pass an input method.
        const bool ime = state.enabled && state.purpose != TextInputPurpose::Password;
        if (ime != imeActive_) {
            imeActive_ = ime;
            if (!imeActive_ && textServices_) {
                textServices_->setActive(false);
            }
            ImmAssociateContextEx(hwnd_, nullptr, imeActive_ ? IACE_DEFAULT : 0U);
            if (imeActive_ && !textServices_) {
                textServices_ = TextServices::create(hwnd_); // Without it, IMM32 does the work.
            }
            if (imeActive_ && textServices_) {
                textServices_->setActive(true);
            }
            if (!imeActive_ && std::exchange(composing_, false)) {
                push(TextInputEvent{Preedit{}});
            }
        }
        if (!imeActive_) {
            return;
        }
        if (textServices_) {
            textServices_->setCursorRect(state.cursorRect);
        }
        const HIMC context = ImmGetContext(hwnd_);
        if (context != nullptr) {
            const auto& rect = state.cursorRect;
            COMPOSITIONFORM composition{};
            composition.dwStyle = CFS_POINT;
            composition.ptCurrentPos = {rect.x, rect.y};
            ImmSetCompositionWindow(context, &composition);

            CANDIDATEFORM candidate{};
            candidate.dwStyle = CFS_EXCLUDE;
            candidate.ptCurrentPos = {rect.x, rect.y};
            candidate.rcArea = {rect.x, rect.y, rect.x + rect.width, rect.y + rect.height};
            ImmSetCandidateWindow(context, &candidate);
            ImmReleaseContext(hwnd_, context);
        }
    }

    void setClipboard(std::string text) override { writeClipboard(hwnd_, text); }

    void requestPaste() override {
        if (auto text = readClipboard(hwnd_)) {
            push(PasteEvent{std::move(*text)});
        }
    }

    void setCursor(CursorShape shape) override {
        if (shape != cursorShape_) {
            cursorShape_ = shape;
            SetCursor(systemCursor(shape)); // WM_SETCURSOR waits for the next move of the mouse.
        }
    }

    /// Matches the Wayland semantics: the request persists, while the lock is only active
    /// (cursor hidden and clipped, PointerLockEvent{true}) while the window has focus.
    Result<void> setPointerLocked(bool locked) override {
        if (locked == lockRequested_) {
            return {};
        }
        if (!locked) {
            releaseLock();
            return {};
        }
        RAWINPUTDEVICE device{};
        device.usUsagePage = 0x01; // generic desktop
        device.usUsage = 0x02;     // mouse
        device.hwndTarget = hwnd_;
        if (RegisterRawInputDevices(&device, 1, sizeof(device)) == FALSE) {
            return makeError(ErrorCode::Platform, "RegisterRawInputDevices failed");
        }
        lockRequested_ = true;
        if (GetFocus() == hwnd_) {
            activateLock();
        }
        return {};
    }

    [[nodiscard]] bool pointerLocked() const override { return locked_; }

private:
    Win32Window() = default;

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == WM_NCCREATE) {
            // Win32 passes CREATESTRUCTW* in lParam for WM_NCCREATE.
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            auto* created = static_cast<Win32Window*>(create->lpCreateParams);
            created->hwnd_ = hwnd;
            created->scale_ = dpiScale(GetDpiForWindow(hwnd));
            // GWLP_USERDATA stores the window pointer as a pointer-sized integer.
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(created));
        }
        // Recover the Win32Window* stored in GWLP_USERDATA during WM_NCCREATE.
        auto* window = reinterpret_cast<Win32Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (window != nullptr) {
            if (const auto handled = window->handle(message, wParam, lParam)) {
                return *handled;
            }
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    void takeFiles(HDROP drop) {
        constexpr UINT kCount = 0xFFFFFFFFU;
        FileDropEvent event;
        const UINT count = DragQueryFileW(drop, kCount, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            std::wstring path(DragQueryFileW(drop, i, nullptr, 0), L'\0');
            DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size() + 1));
            event.paths.emplace_back(std::move(path));
        }
        POINT at{};
        DragQueryPoint(drop, &at);
        DragFinish(drop);
        event.x = at.x;
        event.y = at.y;
        if (!event.paths.empty()) {
            push(std::move(event));
        }
    }

    std::optional<LRESULT> handle(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
        case WM_DROPFILES:
            // WM_DROPFILES carries its handle in wParam.
            takeFiles(reinterpret_cast<HDROP>(wParam));
            return 0;
        case WM_CLOSE:
            push(CloseRequestedEvent{});
            return 0;
        case WM_SIZE:
            updateClientSize();
            if (locked_) {
                applyClip();
            }
            return 0;
        case WM_MOVE:
            if (locked_) {
                applyClip();
            }
            if (textServices_) {
                textServices_->windowMoved();
            }
            return 0;
        case WM_DPICHANGED: {
            const double previousScale = scale_;
            scale_ = dpiScale(HIWORD(wParam));
            // Win32 passes the suggested window RECT* in lParam for WM_DPICHANGED.
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (fullscreen_) {
                coverMonitor();
            } else {
                SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            updateClientSize(scale_ != previousScale);
            return 0;
        }
        case WM_DISPLAYCHANGE:
            colorMonitor_ = nullptr; // HDR may have been switched on or off.
            if (fullscreen_) {
                coverMonitor();
            }
            return std::nullopt;
        case WM_SETFOCUS:
            push(FocusEvent{true});
            if (textServices_) {
                textServices_->focusGained();
            }
            if (lockRequested_) {
                activateLock();
            }
            return 0;
        case WM_KILLFOCUS:
            push(FocusEvent{false});
            deactivateLock();
            return 0;
        case WM_SYSCOMMAND:
            // A bare Alt or F10 would enter the modal menu loop and stall the frame loop.
            if ((wParam & 0xFFF0U) == SC_KEYMENU) {
                return 0;
            }
            return std::nullopt;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYUP: {
            const bool pressed = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
            if (pressed && wParam == VK_PROCESSKEY) {
                return std::nullopt; // An input method took it, e.g. Enter to end a composition.
            }
            const bool repeat = pressed && (lParam & (LPARAM{1} << 30)) != 0;
            std::uint32_t scancode = (static_cast<std::uint32_t>(lParam) >> 16U) & 0xFFU;
            if ((lParam & (LPARAM{1} << 24)) != 0) {
                scancode |= 0xE000U;
            }
            const KeyCode key = keyCodeFromSet1Scancode(scancode);
            const KeyCode label = labelOf(key, wParam);
            if (repeat) {
                push(KeyRepeatEvent{key, label});
            } else {
                push(KeyEvent{key, scancode, pressed, label});
            }
            // Let Alt+F4 and other system keys keep their default behaviour.
            return std::nullopt;
        }
        case WM_IME_STARTCOMPOSITION:
            composing_ = imeActive_;
            return 0;
        case WM_IME_COMPOSITION:
            if (imeActive_) {
                onImeComposition(lParam);
            }
            // DefWindowProcW would forward the result as WM_IME_CHAR/WM_CHAR.
            return 0;
        case WM_IME_ENDCOMPOSITION:
            if (std::exchange(composing_, false)) {
                push(TextInputEvent{Preedit{}});
            }
            return 0;
        case WM_IME_CHAR:
            return 0;
        case WM_CHAR:
            if (!composing_) {
                onChar(static_cast<wchar_t>(wParam));
            }
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lParam) != HTCLIENT) {
                return std::nullopt; // The frame has cursors of its own.
            }
            SetCursor(systemCursor(cursorShape_));
            return TRUE;
        case WM_MOUSEMOVE:
            if (!locked_) {
                push(MouseMoveEvent{static_cast<double>(GET_X_LPARAM(lParam)),
                                    static_cast<double>(GET_Y_LPARAM(lParam))});
            }
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
            onMouseButton(MouseButton::Left, message == WM_LBUTTONDOWN, wParam);
            return 0;
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
            onMouseButton(MouseButton::Right, message == WM_RBUTTONDOWN, wParam);
            return 0;
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
            onMouseButton(MouseButton::Middle, message == WM_MBUTTONDOWN, wParam);
            return 0;
        case WM_XBUTTONDOWN:
        case WM_XBUTTONUP:
            onMouseButton(GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? MouseButton::Back
                                                                 : MouseButton::Forward,
                          message == WM_XBUTTONDOWN, wParam);
            return TRUE;
        case WM_MOUSEWHEEL:
            push(ScrollEvent{0.0, GET_WHEEL_DELTA_WPARAM(wParam) / double{WHEEL_DELTA}});
            return 0;
        case WM_MOUSEHWHEEL:
            push(ScrollEvent{GET_WHEEL_DELTA_WPARAM(wParam) / double{WHEEL_DELTA}, 0.0});
            return 0;
        case WM_INPUT:
            // Win32 passes HRAWINPUT in lParam for WM_INPUT.
            onRawInput(reinterpret_cast<HRAWINPUT>(lParam));
            return std::nullopt;
        default:
            return std::nullopt;
        }
    }

    void takeTextChanges() {
        if (textServices_) {
            for (TextInputEvent& change : textServices_->takeChanges()) {
                push(std::move(change));
            }
        }
    }

    void onImeComposition(LPARAM flags) {
        composing_ = true;
        const HIMC context = ImmGetContext(hwnd_);
        // A test reader can supply strings under Wine without an active IME context.
        if (context != nullptr || compositionReader != &ImmGetCompositionStringW) {
            if ((flags & GCS_RESULTSTR) != 0) {
                if (const auto result = readComposition(context, GCS_RESULTSTR)) {
                    push(TextInputEvent{Commit{narrow(*result)}});
                }
            }
            if ((flags & GCS_COMPSTR) != 0) {
                if (const auto preedit = readComposition(context, GCS_COMPSTR)) {
                    const auto offset =
                        utf8Cursor(*preedit, compositionReader(context, GCS_CURSORPOS, nullptr, 0));
                    push(TextInputEvent{Preedit{narrow(*preedit), offset, offset}});
                }
            }
        }
        if (context != nullptr) {
            ImmReleaseContext(hwnd_, context);
        }
    }

    void onChar(wchar_t unit) {
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            highSurrogate_ = unit;
            return;
        }
        char32_t cp = unit;
        if (unit < 0xDC00 || unit > 0xDFFF) {
            highSurrogate_ = 0; // an unpaired high surrogate is dropped
        } else {
            if (highSurrogate_ == 0) {
                return;
            }
            cp = 0x10000 + ((static_cast<char32_t>(highSurrogate_) - 0xD800) << 10U) +
                 (static_cast<char32_t>(unit) - 0xDC00);
            highSurrogate_ = 0;
        }
        if (cp >= 0x20 && cp != 0x7F) {
            push(encodeUtf8(cp));
        }
    }

    void onRawInput(HRAWINPUT handle) {
        if (!locked_) {
            return;
        }
        RAWINPUT input{};
        UINT size = sizeof(input);
        if (GetRawInputData(handle, RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) ==
                static_cast<UINT>(-1) ||
            input.header.dwType != RIM_TYPEMOUSE) {
            return;
        }
        const RAWMOUSE& mouse = input.data.mouse;
        if ((mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0 &&
            (mouse.lLastX != 0 || mouse.lLastY != 0)) {
            push(MouseDeltaEvent{static_cast<double>(mouse.lLastX),
                                 static_cast<double>(mouse.lLastY)});
        }
    }

    static double dpiScale(UINT dpi) noexcept {
        return dpi != 0 ? static_cast<double>(dpi) / kBaseDpi : 1.0;
    }

    void updateClientSize(bool scaleChanged = false) {
        RECT client{};
        GetClientRect(hwnd_, &client);
        const Extent extent{static_cast<std::uint32_t>(client.right - client.left),
                            static_cast<std::uint32_t>(client.bottom - client.top)};
        if (extent != extent_ || scaleChanged) {
            extent_ = extent;
            push(ResizeEvent{extent.width, extent.height, scale_});
        }
    }

    /// Follows the window to another monitor, and the monitor to another mode.
    void updateDisplayColor() {
        HMONITOR monitor = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        if (monitor == colorMonitor_) {
            return;
        }
        colorMonitor_ = monitor;
        const DisplayColorInfo color = queryDisplayColor(monitor);
        if (color != displayColor_) {
            displayColor_ = color;
            push(DisplayColorChanged{});
        }
    }

    void applyClip() {
        RECT client{};
        GetClientRect(hwnd_, &client);
        POINT corners[2] = {{client.left, client.top}, {client.right, client.bottom}};
        MapWindowPoints(hwnd_, nullptr, corners, 2);
        const RECT screen{corners[0].x, corners[0].y, corners[1].x, corners[1].y};
        ClipCursor(&screen);
    }

    void activateLock() {
        if (locked_) {
            return;
        }
        locked_ = true;
        applyClip();
        ShowCursor(FALSE);
        push(PointerLockEvent{true});
    }

    void deactivateLock() {
        if (!locked_) {
            return;
        }
        locked_ = false;
        ClipCursor(nullptr);
        ShowCursor(TRUE);
        push(PointerLockEvent{false});
    }

    void releaseLock() {
        if (!lockRequested_) {
            return;
        }
        lockRequested_ = false;
        deactivateLock();
        RAWINPUTDEVICE device{};
        device.usUsagePage = 0x01;
        device.usUsage = 0x02;
        device.dwFlags = RIDEV_REMOVE;
        device.hwndTarget = nullptr;
        RegisterRawInputDevices(&device, 1, sizeof(device));
    }

    /// Captures the mouse while any button is down: a drag that ends outside the window still
    /// brings its release. `wParam`: of the message, with the buttons that are down after it.
    void onMouseButton(MouseButton button, bool pressed, WPARAM wParam) {
        const DWORD at = GetMessagePos();
        const std::uint8_t clicks =
            pressed ? clicks_.press(button, static_cast<DWORD>(GetMessageTime()) * kNsPerMs,
                                    GET_X_LPARAM(at), GET_Y_LPARAM(at),
                                    {.intervalNs = GetDoubleClickTime() * kNsPerMs,
                                     .distance = GetSystemMetrics(SM_CXDOUBLECLK) / 2.0})
                    : std::uint8_t{1};
        push(MouseButtonEvent{button, pressed, clicks});
        constexpr WORD kButtons = MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2;
        if (pressed) {
            SetCapture(hwnd_);
        } else if ((GET_KEYSTATE_WPARAM(wParam) & kButtons) == 0 && GetCapture() == hwnd_) {
            ReleaseCapture();
        }
    }

    void push(WindowEventPayload payload) {
        pending_.push_back(WindowEvent{monotonicNanoseconds(), std::move(payload)});
    }

    void coverMonitor() {
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        if (GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &monitor) ==
            FALSE) {
            return;
        }
        const RECT& area = monitor.rcMonitor;
        SetWindowPos(hwnd_, HWND_TOP, area.left, area.top, area.right - area.left,
                     area.bottom - area.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    Extent extent_{};
    double scale_ = 1.0;
    HMONITOR colorMonitor_ = nullptr; ///< The one of displayColor_; null: to be queried.
    DisplayColorInfo displayColor_;
    bool fullscreen_ = false;
    WINDOWPLACEMENT windowed_{}; ///< Valid while fullscreen.
    CursorShape cursorShape_ = CursorShape::Arrow;
    ClickCounter clicks_;
    bool lockRequested_ = false;
    bool locked_ = false;
    bool imeActive_ = false;
    bool composing_ = false;
    wchar_t highSurrogate_ = 0;
    std::unique_ptr<TextServices> textServices_; ///< Made when text input first turns on.
    std::vector<WindowEvent> pending_;
};

} // namespace

CompositionStringReader setCompositionStringReaderForTest(CompositionStringReader reader) {
    return std::exchange(compositionReader, reader);
}

Result<std::unique_ptr<Window>> createWin32Window(const WindowDesc& desc) {
    return Win32Window::create(desc);
}

} // namespace kagami::platform::detail

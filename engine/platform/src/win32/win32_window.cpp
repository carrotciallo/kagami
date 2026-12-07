// SPDX-License-Identifier: Apache-2.0
// Win32 backend: per-monitor DPI v2, scancode-based keys, UTF-16 -> UTF-8 text, raw-input mouse
// deltas with a clipped, hidden cursor for pointer lock. Build-verified in hosted CI; runtime
// behaviour is unverified until a Windows test machine exists (roadmap Phase 1).

#include "backends.hpp"

#include <kagami/platform/system.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// Wide-character Win32 API throughout; also makes resource macros such as IDC_ARROW LPCWSTR.
#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>
#include <windowsx.h>

#include <optional>
#include <string>
#include <vector>

namespace kagami::platform::detail {

namespace {

constexpr wchar_t kWindowClass[] = L"KagamiWindow";
constexpr double kBaseDpi = 96.0;

std::wstring widen(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int length =
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(),
                        length);
    return result;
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
        const UINT dpi = GetDpiForSystem();
        RECT rect{0, 0, MulDiv(static_cast<int>(desc.width), static_cast<int>(dpi), 96),
                  MulDiv(static_cast<int>(desc.height), static_cast<int>(dpi), 96)};
        AdjustWindowRectExForDpi(&rect, style, FALSE, 0, dpi);
        const std::wstring title = widen(desc.title);
        window->hwnd_ =
            CreateWindowExW(0, kWindowClass, title.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT,
                            rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
                            instance, window.get());
        if (window->hwnd_ == nullptr) {
            return makeError(ErrorCode::Platform, "CreateWindowExW failed");
        }
        window->scale_ = GetDpiForWindow(window->hwnd_) / kBaseDpi;
        ShowWindow(window->hwnd_, SW_SHOW);
        window->updateClientSize();
        return std::unique_ptr<Window>(std::move(window));
    }

    Win32Window(const Win32Window&) = delete;
    Win32Window& operator=(const Win32Window&) = delete;
    Win32Window(Win32Window&&) = delete;
    Win32Window& operator=(Win32Window&&) = delete;

    ~Win32Window() override {
        if (hwnd_ != nullptr) {
            releaseLock();
            SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
            DestroyWindow(hwnd_);
        }
    }

    Result<void> pollEvents(std::vector<WindowEvent>& out) override {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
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

    Result<void> setPointerLocked(bool locked) override {
        if (locked == locked_) {
            return {};
        }
        if (!locked) {
            releaseLock();
            push(PointerLockEvent{false});
            return {};
        }
        RAWINPUTDEVICE device{};
        device.usUsagePage = 0x01; // generic desktop
        device.usUsage = 0x02;     // mouse
        device.hwndTarget = hwnd_;
        if (RegisterRawInputDevices(&device, 1, sizeof(device)) == FALSE) {
            return makeError(ErrorCode::Platform, "RegisterRawInputDevices failed");
        }
        locked_ = true;
        applyClip();
        ShowCursor(FALSE);
        push(PointerLockEvent{true});
        return {};
    }

    [[nodiscard]] bool pointerLocked() const override { return locked_; }

private:
    Win32Window() = default;

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                              reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* window = reinterpret_cast<Win32Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (window != nullptr) {
            if (const auto handled = window->handle(message, wParam, lParam)) {
                return *handled;
            }
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    std::optional<LRESULT> handle(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
        case WM_CLOSE:
            push(CloseRequestedEvent{});
            return 0;
        case WM_SIZE:
            updateClientSize();
            return 0;
        case WM_DPICHANGED: {
            scale_ = HIWORD(wParam) / kBaseDpi;
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            updateClientSize();
            return 0;
        }
        case WM_SETFOCUS:
            push(FocusEvent{true});
            if (locked_) {
                applyClip();
            }
            return 0;
        case WM_KILLFOCUS:
            push(FocusEvent{false});
            ClipCursor(nullptr);
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYUP: {
            const bool pressed = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
            const bool repeat = pressed && (lParam & (LPARAM{1} << 30)) != 0;
            if (!repeat) {
                std::uint32_t scancode = (static_cast<std::uint32_t>(lParam) >> 16U) & 0xFFU;
                if ((lParam & (LPARAM{1} << 24)) != 0) {
                    scancode |= 0xE000U;
                }
                push(KeyEvent{keyCodeFromSet1Scancode(scancode), scancode, pressed});
            }
            // Let Alt+F4 and other system keys keep their default behaviour.
            return std::nullopt;
        }
        case WM_CHAR:
            onChar(static_cast<wchar_t>(wParam));
            return 0;
        case WM_MOUSEMOVE:
            if (!locked_) {
                push(MouseMoveEvent{static_cast<double>(GET_X_LPARAM(lParam)),
                                    static_cast<double>(GET_Y_LPARAM(lParam))});
            }
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
            push(MouseButtonEvent{MouseButton::Left, message == WM_LBUTTONDOWN});
            return 0;
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
            push(MouseButtonEvent{MouseButton::Right, message == WM_RBUTTONDOWN});
            return 0;
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
            push(MouseButtonEvent{MouseButton::Middle, message == WM_MBUTTONDOWN});
            return 0;
        case WM_XBUTTONDOWN:
        case WM_XBUTTONUP:
            push(MouseButtonEvent{GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? MouseButton::Back
                                                                         : MouseButton::Forward,
                                  message == WM_XBUTTONDOWN});
            return TRUE;
        case WM_MOUSEWHEEL:
            push(ScrollEvent{0.0, GET_WHEEL_DELTA_WPARAM(wParam) / double{WHEEL_DELTA}});
            return 0;
        case WM_MOUSEHWHEEL:
            push(ScrollEvent{GET_WHEEL_DELTA_WPARAM(wParam) / double{WHEEL_DELTA}, 0.0});
            return 0;
        case WM_INPUT:
            onRawInput(reinterpret_cast<HRAWINPUT>(lParam));
            return std::nullopt;
        default:
            return std::nullopt;
        }
    }

    void onChar(wchar_t unit) {
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            highSurrogate_ = unit;
            return;
        }
        char32_t cp = unit;
        if (unit >= 0xDC00 && unit <= 0xDFFF) {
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

    void updateClientSize() {
        RECT client{};
        GetClientRect(hwnd_, &client);
        const Extent extent{static_cast<std::uint32_t>(client.right - client.left),
                            static_cast<std::uint32_t>(client.bottom - client.top)};
        if (extent != extent_) {
            extent_ = extent;
            push(ResizeEvent{extent.width, extent.height, scale_});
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

    void releaseLock() {
        if (!locked_) {
            return;
        }
        locked_ = false;
        ClipCursor(nullptr);
        ShowCursor(TRUE);
        RAWINPUTDEVICE device{};
        device.usUsagePage = 0x01;
        device.usUsage = 0x02;
        device.dwFlags = RIDEV_REMOVE;
        device.hwndTarget = nullptr;
        RegisterRawInputDevices(&device, 1, sizeof(device));
    }

    void push(WindowEventPayload payload) {
        pending_.push_back(WindowEvent{monotonicNanoseconds(), payload});
    }

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    Extent extent_{};
    double scale_ = 1.0;
    bool locked_ = false;
    wchar_t highSurrogate_ = 0;
    std::vector<WindowEvent> pending_;
};

} // namespace

Result<std::unique_ptr<Window>> createWin32Window(const WindowDesc& desc) {
    return Win32Window::create(desc);
}

} // namespace kagami::platform::detail

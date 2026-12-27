// SPDX-License-Identifier: Apache-2.0
#pragma once

// OS windows (Charter §1: Win32 on Windows, Wayland on Linux; X11 is not supported).
//
// A Window never draws; the RHI creates a swapchain from nativeHandle(). Events are pulled with
// pollEvents(), which never blocks.

#include <kagami/core/color.hpp>
#include <kagami/core/error.hpp>
#include <kagami/platform/input.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::platform {

enum class WindowBackend : std::uint8_t { Auto, Wayland, Win32 };

[[nodiscard]] std::string_view toString(WindowBackend backend) noexcept;

struct WindowDesc {
    std::string_view title = "Kagami";
    /// Application id (Wayland app_id; unused on Win32).
    std::string_view appId = "dev.kagami.engine";
    /// Requested size in logical units; the compositor may choose another.
    std::uint32_t width = 1280;
    std::uint32_t height = 720;
    /// Auto selects the only backend of the host OS.
    WindowBackend backend = WindowBackend::Auto;
};

/// Opaque handles for swapchain creation. Which fields are set depends on `backend`:
/// Wayland: display = wl_display*, surface = wl_surface*.
/// Win32:   display = HINSTANCE, surface = HWND.
struct NativeWindowHandle {
    WindowBackend backend = WindowBackend::Auto;
    void* display = nullptr;
    void* surface = nullptr;
};

struct Extent {
    std::uint32_t width = 0;
    std::uint32_t height = 0;

    friend constexpr bool operator==(const Extent&, const Extent&) = default;
};

enum class DisplayColorSource : std::uint8_t { Default, Wayland, Dxgi };

/// Luminances are cd/m². Unknown display data retains the Mirror-0 1000-nit preset;
/// absent target primaries let the renderer choose its fallback limiting gamut.
struct DisplayColorInfo {
    double peakNits = 1000.0;
    double minNits = 0.0;
    double referenceNits = color::kPaperWhiteNits;
    std::optional<color::RgbColorSpace> primaries;
    DisplayColorSource source = DisplayColorSource::Default;

    friend bool operator==(const DisplayColorInfo&, const DisplayColorInfo&) = default;
};

enum class TextInputPurpose : std::uint8_t { Normal, Password, Number };

struct TextInputRect {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
    friend bool operator==(const TextInputRect&, const TextInputRect&) = default;
};

struct TextInputState {
    bool enabled = false;
    TextInputRect cursorRect; ///< Framebuffer pixels.
    TextInputPurpose purpose = TextInputPurpose::Normal;
    std::string surroundingText;
    std::uint32_t caret = 0; ///< Byte offset in surroundingText.
    friend bool operator==(const TextInputState&, const TextInputState&) = default;
};

/// The system draws each of them in its own theme.
enum class CursorShape : std::uint8_t {
    Arrow,
    Text,
    ResizeHorizontal,
    ResizeVertical,
    ResizeCorner, ///< Of the lower right corner.
    NotAllowed
};

class Window {
public:
    [[nodiscard]] static Result<std::unique_ptr<Window>> create(const WindowDesc& desc);

    Window() = default;
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;
    Window(Window&&) = delete;
    Window& operator=(Window&&) = delete;
    virtual ~Window() = default;

    /// Dispatches pending OS events and appends them to `out` in arrival order.
    /// Fails only when the connection to the display server is lost.
    virtual Result<void> pollEvents(std::vector<WindowEvent>& out) = 0;

    /// Current framebuffer size in pixels (logical size times content scale).
    [[nodiscard]] virtual Extent framebufferExtent() const = 0;
    /// True while a compositor-reported interactive resize is active. False if unavailable.
    [[nodiscard]] virtual bool interactivelyResizing() const noexcept { return false; }
    [[nodiscard]] virtual double contentScale() const = 0;
    [[nodiscard]] virtual NativeWindowHandle nativeHandle() const = 0;
    [[nodiscard]] virtual WindowBackend backend() const = 0;
    [[nodiscard]] virtual DisplayColorInfo displayColorInfo() const { return {}; }

    /// Requests a borderless window over the whole monitor it is on, or the window as it was
    /// before. The compositor answers later, with a ResizeEvent if the size changes; it may also
    /// change the state on its own. There is no exclusive mode: the size of the image is the
    /// business of the renderer.
    virtual void setFullscreen(bool fullscreen) = 0;
    [[nodiscard]] virtual bool fullscreen() const = 0;

    virtual void setTextInput(const TextInputState& state) = 0;

    /// Puts UTF-8 text on the clipboard. Wayland accepts it only as the answer to a key or a
    /// button.
    virtual void setClipboard(std::string text) = 0;
    /// Asks for the text of the clipboard. A PasteEvent brings it, on Wayland after its owner has
    /// sent it; none comes if the clipboard holds no text.
    virtual void requestPaste() = 0;

    /// The shape of the pointer over the window. Pointer lock hides it.
    virtual void setCursor(CursorShape shape) = 0;

    /// Requests relative-mouse mode: the cursor is hidden and confined, and motion arrives as
    /// MouseDeltaEvent. The compositor may grant or revoke the lock later (PointerLockEvent).
    virtual Result<void> setPointerLocked(bool locked) = 0;
    [[nodiscard]] virtual bool pointerLocked() const = 0;
};

} // namespace kagami::platform

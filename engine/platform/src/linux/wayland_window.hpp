// SPDX-License-Identifier: Apache-2.0
#pragma once

// Wayland window backend. Private to engine/platform; tests include it to inspect protocol
// state (keymap, configure, decorations, pointer lock) that the public API does not expose.

#include "backends.hpp"

#include <kagami/platform/window.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct wl_display;
struct wl_registry;
struct wl_compositor;
struct wl_surface;
struct wl_seat;
struct wl_keyboard;
struct wl_pointer;
struct wl_data_device_manager;
struct wl_data_device;
struct wl_data_offer;
struct wl_data_source;
struct xdg_wm_base;
struct xdg_surface;
struct xdg_toplevel;
struct zxdg_decoration_manager_v1;
struct zxdg_toplevel_decoration_v1;
struct wp_fractional_scale_manager_v1;
struct wp_fractional_scale_v1;
struct wp_viewporter;
struct wp_viewport;
struct zwp_relative_pointer_manager_v1;
struct zwp_relative_pointer_v1;
struct zwp_pointer_constraints_v1;
struct zwp_locked_pointer_v1;
struct zwp_input_timestamps_manager_v1;
struct zwp_input_timestamps_v1;
struct wp_cursor_shape_manager_v1;
struct wp_cursor_shape_device_v1;
struct zwp_text_input_manager_v3;
struct zwp_text_input_v3;
struct xkb_context;
struct xkb_keymap;
struct xkb_state;
struct xkb_compose_table;
struct xkb_compose_state;
struct libdecor;
struct libdecor_frame;
struct libdecor_configuration;
struct wp_color_manager_v1;
struct wp_color_management_surface_feedback_v1;
struct wp_image_description_v1;
struct wp_image_description_info_v1;

namespace kagami::platform::detail {

struct LibdecorApi;

struct LibdecorApiDeleter {
    void operator()(LibdecorApi* api) const noexcept;
};

// Not inside WaylandWindow: clang 19 cannot default-construct a nested class with member
// initializers from a std::optional member of its enclosing class.
struct ClipboardTransfer {
    int fd = -1;
    std::uint64_t deadlineNs = 0; ///< Moves on with each byte.
};
/// Another client pastes what the window has copied.
struct ClipboardCopy : ClipboardTransfer {
    std::shared_ptr<const std::string> text;
    std::size_t sent = 0;
};
struct ClipboardPaste : ClipboardTransfer {
    std::string text;
};

class WaylandWindow final : public Window {
public:
    [[nodiscard]] static Result<std::unique_ptr<WaylandWindow>> create(const WindowDesc& desc);
    ~WaylandWindow() override;

    WaylandWindow(const WaylandWindow&) = delete;
    WaylandWindow& operator=(const WaylandWindow&) = delete;
    WaylandWindow(WaylandWindow&&) = delete;
    WaylandWindow& operator=(WaylandWindow&&) = delete;

    Result<void> pollEvents(std::vector<WindowEvent>& out) override;
    [[nodiscard]] Extent framebufferExtent() const override;
    [[nodiscard]] bool interactivelyResizing() const noexcept override { return resizing_; }
    [[nodiscard]] double contentScale() const override { return scale_; }
    [[nodiscard]] NativeWindowHandle nativeHandle() const override;
    [[nodiscard]] WindowBackend backend() const override { return WindowBackend::Wayland; }
    [[nodiscard]] DisplayColorInfo displayColorInfo() const override { return displayColor_; }
    void setFullscreen(bool fullscreen) override;
    [[nodiscard]] bool fullscreen() const override { return sizing_ == Sizing::Fullscreen; }
    void setTextInput(const TextInputState& state) override;
    void setClipboard(std::string text) override;
    void requestPaste() override;
    void setCursor(CursorShape shape) override;
    Result<void> setPointerLocked(bool locked) override;
    [[nodiscard]] bool pointerLocked() const override { return pointerLocked_; }

    // --- Test introspection ---------------------------------------------------------------
    [[nodiscard]] wl_display* display() const noexcept { return display_; }
    [[nodiscard]] wl_surface* surface() const noexcept { return surface_; }
    [[nodiscard]] Extent logicalExtent() const noexcept { return {logicalWidth_, logicalHeight_}; }
    [[nodiscard]] std::uint32_t configureCount() const noexcept { return configureCount_; }
    [[nodiscard]] bool hasKeymap() const noexcept { return keymap_ != nullptr; }
    [[nodiscard]] bool hasKeyboard() const noexcept { return keyboard_ != nullptr; }
    [[nodiscard]] bool hasPointer() const noexcept { return pointer_ != nullptr; }
    [[nodiscard]] bool serverSideDecorations() const noexcept { return serverSideDecorations_; }
    [[nodiscard]] bool usesLibdecor() const noexcept { return libdecor_ != nullptr; }
    [[nodiscard]] bool usesFractionalScale() const noexcept { return fractionalScale_ != nullptr; }
    [[nodiscard]] bool hasInputTimestamps() const noexcept { return timestampsManager_ != nullptr; }
    [[nodiscard]] bool pointerLockRequested() const noexcept { return lockedPointer_ != nullptr; }

    /// Feeds a keyboard key through the same path as wl_keyboard.key (unit tests).
    void injectKeyForTest(std::uint32_t evdevKey, bool pressed);

private:
    WaylandWindow() = default;

    Result<void> connect(const WindowDesc& desc);
    void createXdgToplevel();
    Result<void> createLibdecorFrame();
    void onLibdecorConfigure(libdecor_frame* frame, libdecor_configuration* configuration);
    void destroyDecorations() noexcept;
    void destroyInput() noexcept;
    void createTextInput();
    void destroyTextInput() noexcept;
    void syncTextInput();
    void onTextInputDone(std::uint32_t serial);
    void createDataDevice();
    void destroyClipboard() noexcept;
    /// A new offer of another client; its types follow.
    void onDataOffer(wl_data_offer* offer);
    void onSelection(wl_data_offer* offer);
    void forgetOffer(wl_data_offer* offer) noexcept;
    /// Something is dragged over the window; accepts it if it is files.
    void onDragEnter(std::uint32_t serial, wl_data_offer* offer);
    void onDrop();
    /// Asks another client for its data as `type`.
    [[nodiscard]] std::optional<ClipboardPaste> receive(wl_data_offer* offer, const char* type);
    void takeFiles(std::string_view uris);
    void pumpDrop(std::uint64_t now);
    /// Moves the bytes that the pipes of copies, of the paste and of a drop take without blocking.
    void pumpClipboard();
    void bindColorManager(wl_registry* registry, std::uint32_t name, std::uint32_t version);
    void createColorFeedback();
    void queryDisplayColor();
    void readDisplayColor(wp_image_description_v1* description);
    void finishDisplayColor();
    void destroyColorQuery() noexcept;
    void destroyDisplayColor() noexcept;
    Result<void> dispatchPending();
    void bindGlobal(wl_registry* registry, std::uint32_t name, const char* interface,
                    std::uint32_t version);
    void onSeatCapabilities(std::uint32_t capabilities);
    void attachKeyboard();
    void attachPointer();
    /// Dead keys and compose sequences of the user's locale, looked up as setlocale() does.
    void createComposeState();
    void onKeymap(std::uint32_t format, int fd, std::uint32_t size);
    void onKey(std::uint32_t key, bool pressed);
    void emitKey(std::uint64_t timestamp, std::uint32_t key, bool pressed);
    /// KeyEvent::label
    [[nodiscard]] KeyCode labelOf(std::uint32_t key) const;
    /// The text of a key that went down, after dead keys and compose sequences.
    [[nodiscard]] std::optional<TextEvent> textOf(std::uint32_t key);
    /// Acts for the held key when its time has come; at most once, so a stall brings no burst.
    void repeatKey();
    void onPointerEnter(std::uint32_t serial, double x, double y);
    void onPointerLeave();
    void onPointerMotion(double x, double y);
    void onPointerButton(std::uint32_t button, bool pressed);
    void onPointerAxis(bool vertical, double notches);
    void onScrollFrame();
    void onCloseRequested();
    void releaseKeyboard();
    void releasePointer();
    /// Who decided the size of the window: the user, or the compositor for the time being.
    enum class Sizing : std::uint8_t { Windowed, Maximized, Fullscreen };
    [[nodiscard]] static Sizing sizingOf(bool fullscreen, bool maximized) noexcept;
    /// A width or height of 0 leaves the choice to the window: its last windowed size.
    void applyLogicalSize(std::uint32_t width, std::uint32_t height, Sizing sizing);
    void applyScale(double scale);
    void updateCursor();
    void releasePointerLock();
    void push(WindowEventPayload payload);
    void pushAt(std::uint64_t timestamp, WindowEventPayload payload);
    [[nodiscard]] static std::uint64_t takeTimestamp(std::uint64_t& pending) noexcept;

    wl_display* display_ = nullptr;
    wl_registry* registry_ = nullptr;
    wl_compositor* compositor_ = nullptr;
    xdg_wm_base* wmBase_ = nullptr;
    wl_seat* seat_ = nullptr;
    zxdg_decoration_manager_v1* decorationManager_ = nullptr;
    wp_fractional_scale_manager_v1* fractionalScaleManager_ = nullptr;
    wp_viewporter* viewporter_ = nullptr;
    zwp_relative_pointer_manager_v1* relativePointerManager_ = nullptr;
    zwp_pointer_constraints_v1* pointerConstraints_ = nullptr;
    zwp_input_timestamps_manager_v1* timestampsManager_ = nullptr;
    wp_cursor_shape_manager_v1* cursorShapeManager_ = nullptr;

    zwp_text_input_manager_v3* textInputManager_ = nullptr;
    zwp_text_input_v3* textInput_ = nullptr;
    TextInputState textInputState_;
    struct TextInputBatch {
        std::optional<DeleteSurrounding> deletion;
        std::optional<Commit> commit;
        Preedit preedit;
    };
    TextInputBatch textInputBatch_;
    std::uint32_t textInputSerial_ = 0;
    bool textInputEntered_ = false;
    bool textInputActive_ = false;
    bool textInputBlocked_ = false;
    bool textInputDirty_ = false;
    bool textInputHasPreedit_ = false;

    wl_data_device_manager* dataDeviceManager_ = nullptr;
    wl_data_device* dataDevice_ = nullptr;
    struct DataOffer {
        wl_data_offer* offer = nullptr;
        std::size_t type = SIZE_MAX; ///< Index of its best text type.
        bool files = false;
    };
    std::vector<DataOffer> dataOffers_;
    wl_data_offer* selection_ = nullptr; ///< The clipboard of another client; in dataOffers_.
    wl_data_source* dataSource_ = nullptr;
    /// Set while the clipboard is ours: its owner could not wait for itself to send it.
    std::shared_ptr<const std::string> copied_;
    std::vector<ClipboardCopy> copies_;
    std::optional<ClipboardPaste> paste_;
    wl_data_offer* dragged_ = nullptr; ///< Over the window now; in dataOffers_.
    wl_data_offer* dropped_ = nullptr; ///< Until drop_ has its files; in dataOffers_.
    std::optional<ClipboardPaste> drop_;
    double dragX_ = 0.0; ///< Logical pixels, also of the last drop.
    double dragY_ = 0.0;
    std::uint32_t inputSerial_ = 0; ///< Of the last key or button, or of the keyboard's focus.

    wl_surface* surface_ = nullptr;
    wp_color_manager_v1* colorManager_ = nullptr;
    wp_color_management_surface_feedback_v1* colorFeedback_ = nullptr;
    wp_image_description_v1* colorDescription_ = nullptr;
    wp_image_description_info_v1* colorInformation_ = nullptr;
    DisplayColorInfo displayColor_;
    DisplayColorInfo pendingColor_;
    std::uint32_t targetPeak_ = 0;
    std::uint32_t targetMaxCll_ = 0;
    std::uint32_t encodingPeak_ = 0;
    std::optional<std::uint32_t> targetMinimum_;
    bool colorParametric_ = false;
    bool colorIcc_ = false;
    bool colorPq_ = false;
    xdg_surface* xdgSurface_ = nullptr;
    xdg_toplevel* toplevel_ = nullptr;
    zxdg_toplevel_decoration_v1* toplevelDecoration_ = nullptr;
    wp_fractional_scale_v1* fractionalScale_ = nullptr;
    wp_viewport* viewport_ = nullptr;

    std::unique_ptr<LibdecorApi, LibdecorApiDeleter> libdecorApi_;
    libdecor* libdecor_ = nullptr;
    libdecor_frame* libdecorFrame_ = nullptr;

    wl_keyboard* keyboard_ = nullptr;
    wl_pointer* pointer_ = nullptr;
    zwp_input_timestamps_v1* keyboardTimestamps_ = nullptr;
    zwp_input_timestamps_v1* pointerTimestamps_ = nullptr;
    wp_cursor_shape_device_v1* cursorShapeDevice_ = nullptr;
    zwp_relative_pointer_v1* relativePointer_ = nullptr;
    zwp_locked_pointer_v1* lockedPointer_ = nullptr;

    xkb_context* xkbContext_ = nullptr;
    xkb_keymap* keymap_ = nullptr;
    xkb_state* xkbState_ = nullptr;
    xkb_compose_table* composeTable_ = nullptr; ///< Null when the locale has none.
    xkb_compose_state* composeState_ = nullptr;

    // wl_keyboard.repeat_info; these values hold until it comes.
    std::uint64_t repeatDelayNs_ = 600'000'000;
    std::uint64_t repeatIntervalNs_ = 40'000'000; ///< 0: keys do not repeat.
    std::uint32_t repeatKey_ = 0;                 ///< The evdev code of the held key, or 0.
    std::uint64_t repeatNextNs_ = 0;
    std::optional<TextEvent> repeatText_;

    std::vector<WindowEvent> pending_;
    std::uint64_t pendingKeyboardTimestamp_ = 0;
    std::uint64_t pendingPointerTimestamp_ = 0;
    std::uint64_t scrollTimestamp_ = 0;
    std::uint32_t pointerSerial_ = 0;
    CursorShape cursorShape_ = CursorShape::Arrow;
    ClickCounter clicks_;
    double pointerX_ = 0.0; ///< Logical.
    double pointerY_ = 0.0;
    double scrollDiscreteX_ = 0.0;
    double scrollDiscreteY_ = 0.0;
    double scrollContinuousX_ = 0.0;
    double scrollContinuousY_ = 0.0;

    std::uint32_t logicalWidth_ = 0;
    std::uint32_t logicalHeight_ = 0;
    std::uint32_t pendingWidth_ = 0;
    std::uint32_t pendingHeight_ = 0;
    std::uint32_t windowedWidth_ = 0;
    std::uint32_t windowedHeight_ = 0;
    Sizing sizing_ = Sizing::Windowed;
    Sizing pendingSizing_ = Sizing::Windowed;
    double scale_ = 1.0;
    std::uint32_t configureCount_ = 0;
    bool configured_ = false;
    bool resizing_ = false;
    bool pendingResizing_ = false;
    bool serverSideDecorations_ = false;
    bool pointerLocked_ = false;
    bool pointerFocused_ = false;
    bool keyboardFocused_ = false;
    bool closed_ = false;
    std::string title_;
    std::string appId_;
};

} // namespace kagami::platform::detail

// SPDX-License-Identifier: Apache-2.0
// Wayland backend: xdg-shell toplevel (server-side decorations via xdg-decoration, libdecor
// loaded at runtime otherwise), fractional scaling through wp-fractional-scale + wp-viewporter,
// xkbcommon keymaps, relative pointer + pointer constraints for mouse-look, cursor-shape for the
// default cursor and input-timestamps for nanosecond event times.

#include "wayland_window.hpp"

#include "backends.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <cursor-shape-v1-client-protocol.h>
#include <dlfcn.h>
#include <fractional-scale-v1-client-protocol.h>
#include <input-timestamps-unstable-v1-client-protocol.h>
#include <libdecor.h>
#include <pointer-constraints-unstable-v1-client-protocol.h>
#include <poll.h>
#include <relative-pointer-unstable-v1-client-protocol.h>
#include <sys/mman.h>
#include <unistd.h>
#include <viewporter-client-protocol.h>
#include <wayland-client.h>
#include <xdg-decoration-unstable-v1-client-protocol.h>
#include <xdg-shell-client-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <system_error>

namespace kagami::platform::detail {

// --- libdecor, resolved at runtime -------------------------------------------------------------

struct LibdecorApi {
    void* library = nullptr;
    decltype(&::libdecor_new) create = nullptr;
    decltype(&::libdecor_unref) unref = nullptr;
    decltype(&::libdecor_dispatch) dispatch = nullptr;
    decltype(&::libdecor_decorate) decorate = nullptr;
    decltype(&::libdecor_frame_unref) frameUnref = nullptr;
    decltype(&::libdecor_frame_set_title) frameSetTitle = nullptr;
    decltype(&::libdecor_frame_set_app_id) frameSetAppId = nullptr;
    decltype(&::libdecor_frame_map) frameMap = nullptr;
    decltype(&::libdecor_frame_commit) frameCommit = nullptr;
    decltype(&::libdecor_configuration_get_content_size) configurationGetContentSize = nullptr;
    decltype(&::libdecor_state_new) stateNew = nullptr;
    decltype(&::libdecor_state_free) stateFree = nullptr;

    LibdecorApi() = default;
    LibdecorApi(const LibdecorApi&) = delete;
    LibdecorApi& operator=(const LibdecorApi&) = delete;
    LibdecorApi(LibdecorApi&&) = delete;
    LibdecorApi& operator=(LibdecorApi&&) = delete;
    ~LibdecorApi() {
        if (library != nullptr) {
            dlclose(library);
        }
    }

    [[nodiscard]] Result<void> load() {
        library = dlopen("libdecor-0.so.0", RTLD_NOW | RTLD_LOCAL);
        if (library == nullptr) {
            return makeError(ErrorCode::Unsupported,
                             "compositor lacks server-side decorations and libdecor-0.so.0 "
                             "could not be loaded");
        }
        const auto resolve = [this](auto& fn, const char* symbol) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): dlsym result
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(library, symbol));
            return fn != nullptr;
        };
        const bool ok =
            resolve(create, "libdecor_new") && resolve(unref, "libdecor_unref") &&
            resolve(dispatch, "libdecor_dispatch") && resolve(decorate, "libdecor_decorate") &&
            resolve(frameUnref, "libdecor_frame_unref") &&
            resolve(frameSetTitle, "libdecor_frame_set_title") &&
            resolve(frameSetAppId, "libdecor_frame_set_app_id") &&
            resolve(frameMap, "libdecor_frame_map") &&
            resolve(frameCommit, "libdecor_frame_commit") &&
            resolve(configurationGetContentSize, "libdecor_configuration_get_content_size") &&
            resolve(stateNew, "libdecor_state_new") && resolve(stateFree, "libdecor_state_free");
        if (!ok) {
            return makeError(ErrorCode::Unsupported, "libdecor-0.so.0 lacks required symbols");
        }
        return {};
    }
};

namespace {

WaylandWindow* self(void* data) noexcept {
    return static_cast<WaylandWindow*>(data);
}

template <typename T>
void destroyIf(T*& object, void (*destroy)(T*)) noexcept {
    if (object != nullptr) {
        destroy(object);
        object = nullptr;
    }
}

constexpr std::uint32_t kBtnLeft = 0x110;
constexpr std::uint32_t kBtnRight = 0x111;
constexpr std::uint32_t kBtnMiddle = 0x112;
constexpr std::uint32_t kBtnSide = 0x113;
constexpr std::uint32_t kBtnExtra = 0x114;

MouseButton mouseButtonFromLinux(std::uint32_t button) noexcept {
    switch (button) {
    case kBtnLeft:
        return MouseButton::Left;
    case kBtnRight:
        return MouseButton::Right;
    case kBtnMiddle:
        return MouseButton::Middle;
    case kBtnSide:
        return MouseButton::Back;
    case kBtnExtra:
        return MouseButton::Forward;
    default:
        return MouseButton::Other;
    }
}

/// Continuous wl_pointer axis units per wheel notch (libinput's default).
constexpr double kAxisUnitsPerNotch = 15.0;

std::uint64_t timestampFromParts(std::uint32_t secHi, std::uint32_t secLo,
                                 std::uint32_t nsec) noexcept {
    const std::uint64_t seconds = (std::uint64_t{secHi} << 32U) | secLo;
    return (seconds * 1'000'000'000ULL) + nsec;
}

bool forceLibdecor() noexcept {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read once at window creation
    const char* value = std::getenv("KAGAMI_WAYLAND_FORCE_LIBDECOR");
    return value != nullptr && std::string_view(value) == "1";
}

} // namespace

// --- Creation ----------------------------------------------------------------------------------

Result<std::unique_ptr<Window>> createWaylandWindow(const WindowDesc& desc) {
    auto window = WaylandWindow::create(desc);
    if (!window) {
        return std::unexpected(std::move(window.error()));
    }
    return std::unique_ptr<Window>(std::move(*window));
}

Result<std::unique_ptr<WaylandWindow>> WaylandWindow::create(const WindowDesc& desc) {
    std::unique_ptr<WaylandWindow> window(new WaylandWindow());
    if (auto connected = window->connect(desc); !connected) {
        return std::unexpected(std::move(connected.error()));
    }
    return window;
}

Result<void> WaylandWindow::connect(const WindowDesc& desc) {
    title_ = std::string(desc.title);
    appId_ = std::string(desc.appId);
    logicalWidth_ = std::max<std::uint32_t>(desc.width, 1);
    logicalHeight_ = std::max<std::uint32_t>(desc.height, 1);

    display_ = wl_display_connect(nullptr);
    if (display_ == nullptr) {
        return makeError(ErrorCode::Platform, "cannot connect to the Wayland display");
    }
    xkbContext_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (xkbContext_ == nullptr) {
        return makeError(ErrorCode::Platform, "xkb_context_new failed");
    }

    static constexpr wl_registry_listener kRegistryListener{
        .global =
            [](void* data, wl_registry* registry, std::uint32_t name, const char* interface,
               std::uint32_t version) {
                self(data)->bindGlobal(registry, name, interface, version);
            },
        .global_remove = [](void*, wl_registry*, std::uint32_t) {},
    };
    registry_ = wl_display_get_registry(display_);
    wl_registry_add_listener(registry_, &kRegistryListener, this);
    // First roundtrip delivers the globals; the second the seat capabilities and keymap.
    if (wl_display_roundtrip(display_) < 0 || wl_display_roundtrip(display_) < 0) {
        return makeError(ErrorCode::Platform, "Wayland roundtrip failed during setup");
    }
    if (compositor_ == nullptr || wmBase_ == nullptr) {
        return makeError(ErrorCode::Unsupported,
                         "compositor lacks wl_compositor >= 4 or xdg_wm_base");
    }

    static constexpr wl_surface_listener kSurfaceListener{
        .enter = [](void*, wl_surface*, wl_output*) {},
        .leave = [](void*, wl_surface*, wl_output*) {},
        .preferred_buffer_scale =
            [](void* data, wl_surface* surface, std::int32_t factor) {
                WaylandWindow* window = self(data);
                if (window->fractionalScale_ == nullptr && factor > 0) {
                    window->bufferScale_ = factor;
                    wl_surface_set_buffer_scale(surface, factor);
                    window->applyScale(static_cast<double>(factor));
                }
            },
        .preferred_buffer_transform = [](void*, wl_surface*, std::uint32_t) {},
    };
    surface_ = wl_compositor_create_surface(compositor_);
    wl_surface_add_listener(surface_, &kSurfaceListener, this);

    if (fractionalScaleManager_ != nullptr && viewporter_ != nullptr) {
        static constexpr wp_fractional_scale_v1_listener kFractionalListener{
            .preferred_scale =
                [](void* data, wp_fractional_scale_v1*, std::uint32_t scale120) {
                    self(data)->applyScale(static_cast<double>(scale120) / 120.0);
                },
        };
        fractionalScale_ =
            wp_fractional_scale_manager_v1_get_fractional_scale(fractionalScaleManager_, surface_);
        wp_fractional_scale_v1_add_listener(fractionalScale_, &kFractionalListener, this);
        viewport_ = wp_viewporter_get_viewport(viewporter_, surface_);
    }

    if (decorationManager_ != nullptr && !forceLibdecor()) {
        if (auto created = createXdgToplevel(); !created) {
            return created;
        }
    } else if (auto created = createLibdecorFrame(); !created) {
        return created;
    }

    // Wait for the first configure; the window is usable once it has been acknowledged.
    while (!configured_ && !closed_) {
        const int result = libdecor_ != nullptr ? libdecorApi_->dispatch(libdecor_, -1)
                                                : wl_display_dispatch(display_);
        if (result < 0) {
            return makeError(ErrorCode::Platform, "Wayland dispatch failed awaiting configure");
        }
    }
    if (!configured_) {
        return makeError(ErrorCode::Platform, "window was closed before its first configure");
    }
    return {};
}

Result<void> WaylandWindow::createXdgToplevel() {
    static constexpr xdg_surface_listener kXdgSurfaceListener{
        .configure =
            [](void* data, xdg_surface* surface, std::uint32_t serial) {
                WaylandWindow* window = self(data);
                xdg_surface_ack_configure(surface, serial);
                window->applyLogicalSize(window->pendingWidth_, window->pendingHeight_);
                window->configured_ = true;
                ++window->configureCount_;
            },
    };
    static constexpr xdg_toplevel_listener kToplevelListener{
        .configure =
            [](void* data, xdg_toplevel*, std::int32_t width, std::int32_t height, wl_array*) {
                self(data)->pendingWidth_ = static_cast<std::uint32_t>(std::max(width, 0));
                self(data)->pendingHeight_ = static_cast<std::uint32_t>(std::max(height, 0));
            },
        .close = [](void* data, xdg_toplevel*) { self(data)->onCloseRequested(); },
        .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) {},
        .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) {},
    };
    static constexpr zxdg_toplevel_decoration_v1_listener kDecorationListener{
        .configure =
            [](void* data, zxdg_toplevel_decoration_v1*, std::uint32_t mode) {
                self(data)->serverSideDecorations_ =
                    mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
            },
    };

    xdgSurface_ = xdg_wm_base_get_xdg_surface(wmBase_, surface_);
    xdg_surface_add_listener(xdgSurface_, &kXdgSurfaceListener, this);
    toplevel_ = xdg_surface_get_toplevel(xdgSurface_);
    xdg_toplevel_add_listener(toplevel_, &kToplevelListener, this);
    xdg_toplevel_set_title(toplevel_, title_.c_str());
    xdg_toplevel_set_app_id(toplevel_, appId_.c_str());

    toplevelDecoration_ =
        zxdg_decoration_manager_v1_get_toplevel_decoration(decorationManager_, toplevel_);
    zxdg_toplevel_decoration_v1_add_listener(toplevelDecoration_, &kDecorationListener, this);
    zxdg_toplevel_decoration_v1_set_mode(toplevelDecoration_,
                                         ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    wl_surface_commit(surface_);
    return {};
}

void WaylandWindow::onLibdecorConfigure(libdecor_frame* frame,
                                        libdecor_configuration* configuration) {
    int width = 0;
    int height = 0;
    if (!libdecorApi_->configurationGetContentSize(configuration, frame, &width, &height) ||
        width <= 0 || height <= 0) {
        width = static_cast<int>(logicalWidth_);
        height = static_cast<int>(logicalHeight_);
    }
    // The viewport destination is double-buffered: set it before frameCommit's surface commit.
    applyLogicalSize(static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height));
    libdecor_state* state = libdecorApi_->stateNew(width, height);
    libdecorApi_->frameCommit(frame, state, configuration);
    libdecorApi_->stateFree(state);
    configured_ = true;
    ++configureCount_;
}

Result<void> WaylandWindow::createLibdecorFrame() {
    libdecorApi_ = std::make_unique<LibdecorApi>();
    if (auto loaded = libdecorApi_->load(); !loaded) {
        return loaded;
    }
    // Built by assignment: the reserved/optional members differ between libdecor releases.
    static libdecor_interface libdecorInterface = [] {
        libdecor_interface iface{};
        iface.error = [](libdecor*, libdecor_error error, const char* message) {
            logError("libdecor error {}: {}", static_cast<int>(error), message);
        };
        return iface;
    }();
    static libdecor_frame_interface frameInterface = [] {
        libdecor_frame_interface iface{};
        iface.configure = [](libdecor_frame* frame, libdecor_configuration* configuration,
                             void* data) { self(data)->onLibdecorConfigure(frame, configuration); };
        iface.close = [](libdecor_frame*, void* data) { self(data)->onCloseRequested(); };
        iface.commit = [](libdecor_frame*, void* data) { wl_surface_commit(self(data)->surface_); };
        iface.dismiss_popup = [](libdecor_frame*, const char*, void*) {};
        return iface;
    }();

    libdecor_ = libdecorApi_->create(display_, &libdecorInterface);
    if (libdecor_ == nullptr) {
        return makeError(ErrorCode::Platform, "libdecor_new failed");
    }
    libdecorFrame_ = libdecorApi_->decorate(libdecor_, surface_, &frameInterface, this);
    if (libdecorFrame_ == nullptr) {
        return makeError(ErrorCode::Platform, "libdecor_decorate failed");
    }
    libdecorApi_->frameSetTitle(libdecorFrame_, title_.c_str());
    libdecorApi_->frameSetAppId(libdecorFrame_, appId_.c_str());
    libdecorApi_->frameMap(libdecorFrame_);
    return {};
}

void WaylandWindow::bindGlobal(wl_registry* registry, std::uint32_t name, const char* interface,
                               std::uint32_t version) {
    const std::string_view iface(interface);
    const auto bind = [&](const wl_interface* type, std::uint32_t maxVersion) {
        return wl_registry_bind(registry, name, type, std::min(version, maxVersion));
    };
    if (iface == wl_compositor_interface.name && version >= 4) {
        compositorVersion_ = std::min<std::uint32_t>(version, 6);
        compositor_ = static_cast<wl_compositor*>(bind(&wl_compositor_interface, 6));
    } else if (iface == xdg_wm_base_interface.name) {
        static constexpr xdg_wm_base_listener kWmBaseListener{
            .ping = [](void*, xdg_wm_base* base,
                       std::uint32_t serial) { xdg_wm_base_pong(base, serial); },
        };
        wmBase_ = static_cast<xdg_wm_base*>(bind(&xdg_wm_base_interface, 5));
        xdg_wm_base_add_listener(wmBase_, &kWmBaseListener, this);
    } else if (iface == wl_seat_interface.name && seat_ == nullptr) {
        static constexpr wl_seat_listener kSeatListener{
            .capabilities = [](void* data, wl_seat*,
                               std::uint32_t caps) { self(data)->onSeatCapabilities(caps); },
            .name = [](void*, wl_seat*, const char*) {},
        };
        seat_ = static_cast<wl_seat*>(bind(&wl_seat_interface, 7));
        wl_seat_add_listener(seat_, &kSeatListener, this);
    } else if (iface == zxdg_decoration_manager_v1_interface.name) {
        decorationManager_ = static_cast<zxdg_decoration_manager_v1*>(
            bind(&zxdg_decoration_manager_v1_interface, 1));
    } else if (iface == wp_fractional_scale_manager_v1_interface.name) {
        fractionalScaleManager_ = static_cast<wp_fractional_scale_manager_v1*>(
            bind(&wp_fractional_scale_manager_v1_interface, 1));
    } else if (iface == wp_viewporter_interface.name) {
        viewporter_ = static_cast<wp_viewporter*>(bind(&wp_viewporter_interface, 1));
    } else if (iface == zwp_relative_pointer_manager_v1_interface.name) {
        relativePointerManager_ = static_cast<zwp_relative_pointer_manager_v1*>(
            bind(&zwp_relative_pointer_manager_v1_interface, 1));
    } else if (iface == zwp_pointer_constraints_v1_interface.name) {
        pointerConstraints_ = static_cast<zwp_pointer_constraints_v1*>(
            bind(&zwp_pointer_constraints_v1_interface, 1));
    } else if (iface == zwp_input_timestamps_manager_v1_interface.name) {
        timestampsManager_ = static_cast<zwp_input_timestamps_manager_v1*>(
            bind(&zwp_input_timestamps_manager_v1_interface, 1));
    } else if (iface == wp_cursor_shape_manager_v1_interface.name) {
        cursorShapeManager_ = static_cast<wp_cursor_shape_manager_v1*>(
            bind(&wp_cursor_shape_manager_v1_interface, 1));
    }
}

// --- Seat and input ----------------------------------------------------------------------------

void WaylandWindow::onSeatCapabilities(std::uint32_t capabilities) {
    const bool hasKeyboard = (capabilities & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
    if (hasKeyboard && keyboard_ == nullptr) {
        attachKeyboard();
    } else if (!hasKeyboard && keyboard_ != nullptr) {
        destroyIf(keyboardTimestamps_, zwp_input_timestamps_v1_destroy);
        releaseKeyboard();
    }
    const bool hasPointer = (capabilities & WL_SEAT_CAPABILITY_POINTER) != 0;
    if (hasPointer && pointer_ == nullptr) {
        attachPointer();
    } else if (!hasPointer && pointer_ != nullptr) {
        releasePointerLock();
        destroyIf(cursorShapeDevice_, wp_cursor_shape_device_v1_destroy);
        destroyIf(pointerTimestamps_, zwp_input_timestamps_v1_destroy);
        releasePointer();
    }
}

void WaylandWindow::attachKeyboard() {
    static constexpr zwp_input_timestamps_v1_listener kKeyboardTimestampListener{
        .timestamp =
            [](void* data, zwp_input_timestamps_v1*, std::uint32_t hi, std::uint32_t lo,
               std::uint32_t nsec) {
                self(data)->pendingKeyboardTimestamp_ = timestampFromParts(hi, lo, nsec);
            },
    };
    static constexpr wl_keyboard_listener kKeyboardListener{
        .keymap = [](void* data, wl_keyboard*, std::uint32_t format, std::int32_t fd,
                     std::uint32_t size) { self(data)->onKeymap(format, fd, size); },
        .enter =
            [](void* data, wl_keyboard*, std::uint32_t, wl_surface* surface, wl_array*) {
                if (surface == self(data)->surface_) {
                    self(data)->keyboardFocused_ = true;
                    self(data)->push(FocusEvent{true});
                }
            },
        .leave =
            [](void* data, wl_keyboard*, std::uint32_t, wl_surface* surface) {
                if (surface == self(data)->surface_) {
                    self(data)->keyboardFocused_ = false;
                    self(data)->push(FocusEvent{false});
                }
            },
        .key =
            [](void* data, wl_keyboard*, std::uint32_t, std::uint32_t, std::uint32_t key,
               std::uint32_t state) {
                self(data)->onKey(key, state != WL_KEYBOARD_KEY_STATE_RELEASED);
            },
        .modifiers =
            [](void* data, wl_keyboard*, std::uint32_t, std::uint32_t depressed,
               std::uint32_t latched, std::uint32_t locked, std::uint32_t group) {
                if (self(data)->xkbState_ != nullptr) {
                    xkb_state_update_mask(self(data)->xkbState_, depressed, latched, locked, 0, 0,
                                          group);
                }
            },
        .repeat_info = [](void*, wl_keyboard*, std::int32_t, std::int32_t) {},
    };
    keyboard_ = wl_seat_get_keyboard(seat_);
    wl_keyboard_add_listener(keyboard_, &kKeyboardListener, this);
    if (timestampsManager_ != nullptr) {
        keyboardTimestamps_ =
            zwp_input_timestamps_manager_v1_get_keyboard_timestamps(timestampsManager_, keyboard_);
        zwp_input_timestamps_v1_add_listener(keyboardTimestamps_, &kKeyboardTimestampListener,
                                             this);
    }
}

void WaylandWindow::attachPointer() {
    static constexpr zwp_input_timestamps_v1_listener kPointerTimestampListener{
        .timestamp =
            [](void* data, zwp_input_timestamps_v1*, std::uint32_t hi, std::uint32_t lo,
               std::uint32_t nsec) {
                self(data)->pendingPointerTimestamp_ = timestampFromParts(hi, lo, nsec);
            },
    };
    // Built by assignment: wl_pointer_listener gains members with newer libwayland releases,
    // and events beyond the bound version (7) are never sent.
    static const wl_pointer_listener kPointerListener = [] {
        wl_pointer_listener listener{};
        listener.enter = [](void* data, wl_pointer*, std::uint32_t serial, wl_surface* surface,
                            wl_fixed_t x, wl_fixed_t y) {
            if (surface == self(data)->surface_) {
                self(data)->onPointerEnter(serial, wl_fixed_to_double(x), wl_fixed_to_double(y));
            }
        };
        // Pointer events reach every wl_pointer of this client, including while the pointer is
        // over libdecor's decoration surfaces, so everything below is gated on our focus.
        // input-timestamps precede motion, button, axis and axis_stop (not enter): each of those
        // consumes the pending timestamp even when the event itself is dropped.
        listener.leave = [](void* data, wl_pointer*, std::uint32_t, wl_surface* surface) {
            if (surface == self(data)->surface_) {
                self(data)->onPointerLeave();
            }
        };
        listener.motion = [](void* data, wl_pointer*, std::uint32_t, wl_fixed_t x, wl_fixed_t y) {
            self(data)->onPointerMotion(wl_fixed_to_double(x), wl_fixed_to_double(y));
        };
        listener.button = [](void* data, wl_pointer*, std::uint32_t, std::uint32_t,
                             std::uint32_t button, std::uint32_t state) {
            self(data)->onPointerButton(button, state == WL_POINTER_BUTTON_STATE_PRESSED);
        };
        listener.axis = [](void* data, wl_pointer*, std::uint32_t, std::uint32_t axis,
                           wl_fixed_t value) {
            self(data)->onPointerAxis(axis == WL_POINTER_AXIS_VERTICAL_SCROLL,
                                      wl_fixed_to_double(value) / kAxisUnitsPerNotch);
        };
        listener.frame = [](void* data, wl_pointer*) { self(data)->onScrollFrame(); };
        listener.axis_source = [](void*, wl_pointer*, std::uint32_t) {};
        listener.axis_stop = [](void* data, wl_pointer*, std::uint32_t, std::uint32_t) {
            self(data)->pendingPointerTimestamp_ = 0;
        };
        listener.axis_discrete = [](void* data, wl_pointer*, std::uint32_t axis,
                                    std::int32_t discrete) {
            WaylandWindow* window = self(data);
            if (window->pointerFocused_) {
                (axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? window->scrollDiscreteY_
                                                         : window->scrollDiscreteX_) += discrete;
            }
        };
        return listener;
    }();

    pointer_ = wl_seat_get_pointer(seat_);
    wl_pointer_add_listener(pointer_, &kPointerListener, this);
    if (timestampsManager_ != nullptr) {
        pointerTimestamps_ =
            zwp_input_timestamps_manager_v1_get_pointer_timestamps(timestampsManager_, pointer_);
        zwp_input_timestamps_v1_add_listener(pointerTimestamps_, &kPointerTimestampListener, this);
    }
    if (cursorShapeManager_ != nullptr) {
        cursorShapeDevice_ = wp_cursor_shape_manager_v1_get_pointer(cursorShapeManager_, pointer_);
    }
}

void WaylandWindow::onKeymap(std::uint32_t format, int fd, std::uint32_t size) {
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        return;
    }
    void* mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) {
        logWarn("cannot map the Wayland keymap: {}",
                std::error_code(errno, std::generic_category()).message());
        return;
    }
    xkb_keymap* keymap =
        xkb_keymap_new_from_string(xkbContext_, static_cast<const char*>(mapped),
                                   XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(mapped, size);
    if (keymap == nullptr) {
        logWarn("cannot compile the Wayland keymap");
        return;
    }
    if (xkbState_ != nullptr) {
        xkb_state_unref(xkbState_);
    }
    if (keymap_ != nullptr) {
        xkb_keymap_unref(keymap_);
    }
    keymap_ = keymap;
    xkbState_ = xkb_state_new(keymap_);
}

void WaylandWindow::onKey(std::uint32_t key, bool pressed) {
    const std::uint64_t timestamp = takeTimestamp(pendingKeyboardTimestamp_);
    if (keyboardFocused_) {
        emitKey(timestamp, key, pressed);
    }
}

void WaylandWindow::emitKey(std::uint64_t timestamp, std::uint32_t key, bool pressed) {
    pending_.push_back(WindowEvent{timestamp, KeyEvent{keyCodeFromEvdev(key), key, pressed}});
    if (!pressed || xkbState_ == nullptr) {
        return;
    }
    TextEvent text;
    // xkb keycodes are evdev codes offset by 8.
    const int length =
        xkb_state_key_get_utf8(xkbState_, key + 8, text.utf8.data(), text.utf8.size());
    const auto first = static_cast<unsigned char>(text.utf8[0]);
    if (length > 0 && static_cast<std::size_t>(length) < text.utf8.size() && first >= 0x20 &&
        first != 0x7F) {
        pending_.push_back(WindowEvent{timestamp, text});
    }
}

void WaylandWindow::injectKeyForTest(std::uint32_t evdevKey, bool pressed) {
    emitKey(monotonicNanoseconds(), evdevKey, pressed);
}

void WaylandWindow::onPointerEnter(std::uint32_t serial, double x, double y) {
    pointerFocused_ = true;
    pointerSerial_ = serial;
    updateCursor();
    push(MouseMoveEvent{x * scale_, y * scale_});
}

void WaylandWindow::onPointerMotion(double x, double y) {
    const std::uint64_t timestamp = takeTimestamp(pendingPointerTimestamp_);
    if (pointerFocused_ && !pointerLocked_) {
        pushAt(timestamp, MouseMoveEvent{x * scale_, y * scale_});
    }
}

void WaylandWindow::onPointerButton(std::uint32_t button, bool pressed) {
    const std::uint64_t timestamp = takeTimestamp(pendingPointerTimestamp_);
    if (pointerFocused_) {
        pushAt(timestamp, MouseButtonEvent{mouseButtonFromLinux(button), pressed});
    }
}

void WaylandWindow::onPointerAxis(bool vertical, double notches) {
    const std::uint64_t timestamp = takeTimestamp(pendingPointerTimestamp_);
    if (!pointerFocused_) {
        return;
    }
    if (scrollTimestamp_ == 0) {
        scrollTimestamp_ = timestamp;
    }
    (vertical ? scrollContinuousY_ : scrollContinuousX_) += notches;
}

void WaylandWindow::onPointerLeave() {
    pointerFocused_ = false;
    pointerSerial_ = 0; // cursor requests need the serial of the current enter
    scrollDiscreteX_ = scrollDiscreteY_ = scrollContinuousX_ = scrollContinuousY_ = 0.0;
    scrollTimestamp_ = 0;
}

void WaylandWindow::onScrollFrame() {
    const double dx = scrollDiscreteX_ != 0.0 ? scrollDiscreteX_ : scrollContinuousX_;
    const double dy = scrollDiscreteY_ != 0.0 ? scrollDiscreteY_ : scrollContinuousY_;
    if (dx != 0.0 || dy != 0.0) {
        // Wayland: positive vertical axis values scroll down (toward the user).
        pushAt(scrollTimestamp_ != 0 ? scrollTimestamp_ : monotonicNanoseconds(),
               ScrollEvent{dx, -dy});
    }
    scrollDiscreteX_ = scrollDiscreteY_ = scrollContinuousX_ = scrollContinuousY_ = 0.0;
    scrollTimestamp_ = 0;
}

void WaylandWindow::onCloseRequested() {
    closed_ = true;
    push(CloseRequestedEvent{});
}

void WaylandWindow::releaseKeyboard() {
    if (keyboard_ == nullptr) {
        return;
    }
    if (wl_keyboard_get_version(keyboard_) >= WL_KEYBOARD_RELEASE_SINCE_VERSION) {
        wl_keyboard_release(keyboard_);
    } else {
        wl_keyboard_destroy(keyboard_);
    }
    keyboard_ = nullptr;
    keyboardFocused_ = false;
}

void WaylandWindow::releasePointer() {
    if (pointer_ == nullptr) {
        return;
    }
    if (wl_pointer_get_version(pointer_) >= WL_POINTER_RELEASE_SINCE_VERSION) {
        wl_pointer_release(pointer_);
    } else {
        wl_pointer_destroy(pointer_);
    }
    pointer_ = nullptr;
    pointerFocused_ = false;
    pointerSerial_ = 0;
}

void WaylandWindow::updateCursor() {
    if (pointer_ == nullptr || pointerSerial_ == 0) {
        return;
    }
    if (pointerLocked_) {
        wl_pointer_set_cursor(pointer_, pointerSerial_, nullptr, 0, 0);
    } else if (cursorShapeDevice_ != nullptr) {
        wp_cursor_shape_device_v1_set_shape(cursorShapeDevice_, pointerSerial_,
                                            WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
    }
}

Result<void> WaylandWindow::setPointerLocked(bool locked) {
    if (!locked) {
        releasePointerLock();
        return {};
    }
    if (lockedPointer_ != nullptr) {
        return {};
    }
    if (pointer_ == nullptr || pointerConstraints_ == nullptr ||
        relativePointerManager_ == nullptr) {
        return makeError(ErrorCode::Unsupported,
                         "pointer lock needs a pointer, pointer-constraints and relative-pointer");
    }
    static constexpr zwp_locked_pointer_v1_listener kLockListener{
        .locked =
            [](void* data, zwp_locked_pointer_v1*) {
                WaylandWindow* window = self(data);
                window->pointerLocked_ = true;
                window->updateCursor();
                window->push(PointerLockEvent{true});
            },
        .unlocked =
            [](void* data, zwp_locked_pointer_v1*) {
                WaylandWindow* window = self(data);
                window->pointerLocked_ = false;
                window->updateCursor();
                window->push(PointerLockEvent{false});
            },
    };
    static constexpr zwp_relative_pointer_v1_listener kRelativeListener{
        .relative_motion =
            [](void* data, zwp_relative_pointer_v1*, std::uint32_t, std::uint32_t, wl_fixed_t,
               wl_fixed_t, wl_fixed_t dxUnaccel, wl_fixed_t dyUnaccel) {
                WaylandWindow* window = self(data);
                if (window->pointerLocked_) {
                    window->push(MouseDeltaEvent{wl_fixed_to_double(dxUnaccel),
                                                 wl_fixed_to_double(dyUnaccel)});
                }
            },
    };
    lockedPointer_ =
        zwp_pointer_constraints_v1_lock_pointer(pointerConstraints_, surface_, pointer_, nullptr,
                                                ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    zwp_locked_pointer_v1_add_listener(lockedPointer_, &kLockListener, this);
    relativePointer_ =
        zwp_relative_pointer_manager_v1_get_relative_pointer(relativePointerManager_, pointer_);
    zwp_relative_pointer_v1_add_listener(relativePointer_, &kRelativeListener, this);
    // lock_pointer is not double-buffered; committing here would latch a pending configure ack,
    // viewport or buffer scale against a stale buffer. The renderer's next present commits.
    wl_display_flush(display_);
    return {};
}

void WaylandWindow::releasePointerLock() {
    destroyIf(relativePointer_, zwp_relative_pointer_v1_destroy);
    destroyIf(lockedPointer_, zwp_locked_pointer_v1_destroy);
    if (pointerLocked_) {
        pointerLocked_ = false;
        push(PointerLockEvent{false});
    }
    updateCursor();
}

// --- Size, scale and events --------------------------------------------------------------------

void WaylandWindow::applyLogicalSize(std::uint32_t width, std::uint32_t height) {
    const std::uint32_t newWidth = width > 0 ? width : logicalWidth_;
    const std::uint32_t newHeight = height > 0 ? height : logicalHeight_;
    const bool changed = newWidth != logicalWidth_ || newHeight != logicalHeight_ || !configured_;
    logicalWidth_ = newWidth;
    logicalHeight_ = newHeight;
    if (viewport_ != nullptr) {
        wp_viewport_set_destination(viewport_, static_cast<std::int32_t>(logicalWidth_),
                                    static_cast<std::int32_t>(logicalHeight_));
    }
    if (changed) {
        const Extent extent = framebufferExtent();
        push(ResizeEvent{extent.width, extent.height, scale_});
    }
}

void WaylandWindow::applyScale(double scale) {
    if (scale <= 0.0 || scale == scale_) {
        return;
    }
    scale_ = scale;
    if (configured_) {
        const Extent extent = framebufferExtent();
        push(ResizeEvent{extent.width, extent.height, scale_});
    }
}

Extent WaylandWindow::framebufferExtent() const {
    return scaledExtent(logicalWidth_, logicalHeight_, scale_);
}

NativeWindowHandle WaylandWindow::nativeHandle() const {
    return NativeWindowHandle{
        .backend = WindowBackend::Wayland, .display = display_, .surface = surface_};
}

void WaylandWindow::push(WindowEventPayload payload) {
    pushAt(monotonicNanoseconds(), payload);
}

void WaylandWindow::pushAt(std::uint64_t timestamp, WindowEventPayload payload) {
    pending_.push_back(WindowEvent{timestamp, payload});
}

std::uint64_t WaylandWindow::takeTimestamp(std::uint64_t& pendingTimestamp) noexcept {
    const std::uint64_t now = monotonicNanoseconds();
    const std::uint64_t candidate = pendingTimestamp;
    pendingTimestamp = 0;
    return candidate != 0 ? plausibleTimestamp(candidate, now) : now;
}

Result<void> WaylandWindow::dispatchPending() {
    if (libdecor_ != nullptr) {
        if (libdecorApi_->dispatch(libdecor_, 0) < 0 && errno != EINTR) {
            return makeError(ErrorCode::Platform, "libdecor dispatch failed");
        }
        return {};
    }
    while (wl_display_prepare_read(display_) != 0) {
        if (wl_display_dispatch_pending(display_) < 0) {
            return makeError(ErrorCode::Platform, "Wayland dispatch failed");
        }
    }
    if (wl_display_flush(display_) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(display_);
        return makeError(ErrorCode::Platform,
                         "Wayland flush failed: " +
                             std::error_code(errno, std::generic_category()).message());
    }
    pollfd descriptor{.fd = wl_display_get_fd(display_), .events = POLLIN, .revents = 0};
    if (poll(&descriptor, 1, 0) > 0) {
        if (wl_display_read_events(display_) < 0) {
            return makeError(ErrorCode::Platform, "Wayland read failed");
        }
    } else {
        wl_display_cancel_read(display_);
    }
    if (wl_display_dispatch_pending(display_) < 0) {
        return makeError(ErrorCode::Platform, "Wayland dispatch failed");
    }
    return {};
}

Result<void> WaylandWindow::pollEvents(std::vector<WindowEvent>& out) {
    auto dispatched = dispatchPending();
    if (const int error = wl_display_get_error(display_); error != 0) {
        return makeError(ErrorCode::Platform,
                         "Wayland connection error: " +
                             std::error_code(error, std::generic_category()).message());
    }
    if (!dispatched) {
        return dispatched;
    }
    out.insert(out.end(), pending_.begin(), pending_.end());
    pending_.clear();
    return {};
}

WaylandWindow::~WaylandWindow() {
    destroyIf(relativePointer_, zwp_relative_pointer_v1_destroy);
    destroyIf(lockedPointer_, zwp_locked_pointer_v1_destroy);
    destroyIf(cursorShapeDevice_, wp_cursor_shape_device_v1_destroy);
    destroyIf(keyboardTimestamps_, zwp_input_timestamps_v1_destroy);
    destroyIf(pointerTimestamps_, zwp_input_timestamps_v1_destroy);
    releaseKeyboard();
    releasePointer();
    if (xkbState_ != nullptr) {
        xkb_state_unref(xkbState_);
    }
    if (keymap_ != nullptr) {
        xkb_keymap_unref(keymap_);
    }
    if (xkbContext_ != nullptr) {
        xkb_context_unref(xkbContext_);
    }
    destroyIf(toplevelDecoration_, zxdg_toplevel_decoration_v1_destroy);
    destroyIf(toplevel_, xdg_toplevel_destroy);
    destroyIf(xdgSurface_, xdg_surface_destroy);
    if (libdecorFrame_ != nullptr) {
        libdecorApi_->frameUnref(libdecorFrame_);
    }
    if (libdecor_ != nullptr) {
        libdecorApi_->unref(libdecor_);
    }
    destroyIf(fractionalScale_, wp_fractional_scale_v1_destroy);
    destroyIf(viewport_, wp_viewport_destroy);
    destroyIf(surface_, wl_surface_destroy);
    destroyIf(decorationManager_, zxdg_decoration_manager_v1_destroy);
    destroyIf(fractionalScaleManager_, wp_fractional_scale_manager_v1_destroy);
    destroyIf(viewporter_, wp_viewporter_destroy);
    destroyIf(relativePointerManager_, zwp_relative_pointer_manager_v1_destroy);
    destroyIf(pointerConstraints_, zwp_pointer_constraints_v1_destroy);
    destroyIf(timestampsManager_, zwp_input_timestamps_manager_v1_destroy);
    destroyIf(cursorShapeManager_, wp_cursor_shape_manager_v1_destroy);
    if (seat_ != nullptr) {
        // wl_seat.release exists since version 5; older seats can only be destroyed client-side.
        if (wl_seat_get_version(seat_) >= WL_SEAT_RELEASE_SINCE_VERSION) {
            wl_seat_release(seat_);
        } else {
            wl_seat_destroy(seat_);
        }
        seat_ = nullptr;
    }
    destroyIf(wmBase_, xdg_wm_base_destroy);
    destroyIf(compositor_, wl_compositor_destroy);
    destroyIf(registry_, wl_registry_destroy);
    if (display_ != nullptr) {
        wl_display_flush(display_);
        wl_display_disconnect(display_);
    }
}

} // namespace kagami::platform::detail

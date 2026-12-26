// SPDX-License-Identifier: Apache-2.0
// Wayland window lifecycle, registry binding, fractional scaling, event dispatch and teardown.
// Decorations live in wayland_decorations.cpp; seat/keyboard/pointer input in wayland_input.cpp.

#include "backends.hpp"
#include "linux/wayland_helpers.hpp"

#include <kagami/platform/system.hpp>

#include <cursor-shape-v1-client-protocol.h>
#include <fractional-scale-v1-client-protocol.h>
#include <input-timestamps-unstable-v1-client-protocol.h>
#include <pointer-constraints-unstable-v1-client-protocol.h>
#include <poll.h>
#include <relative-pointer-unstable-v1-client-protocol.h>
#include <text-input-unstable-v3-client-protocol.h>
#include <viewporter-client-protocol.h>
#include <wayland-client.h>
#include <xdg-decoration-unstable-v1-client-protocol.h>
#include <xdg-shell-client-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <string_view>
#include <system_error>
#include <utility>

namespace kagami::platform::detail {
namespace {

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
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): the constructor is private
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
    windowedWidth_ = logicalWidth_;
    windowedHeight_ = logicalHeight_;

    display_ = wl_display_connect(nullptr);
    if (display_ == nullptr) {
        return makeError(ErrorCode::Platform, "cannot connect to the Wayland display");
    }
    xkbContext_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (xkbContext_ == nullptr) {
        return makeError(ErrorCode::Platform, "xkb_context_new failed");
    }
    createComposeState();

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
                    wl_surface_set_buffer_scale(surface, factor);
                    window->applyScale(static_cast<double>(factor));
                }
            },
        .preferred_buffer_transform = [](void*, wl_surface*, std::uint32_t) {},
    };
    surface_ = wl_compositor_create_surface(compositor_);
    wl_surface_add_listener(surface_, &kSurfaceListener, this);
    createColorFeedback();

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
        createXdgToplevel();
    } else if (auto created = createLibdecorFrame(); !created) {
        return created;
    }

    // Wait for the first configure; the window is usable once it has been acknowledged.
    while (!configured_ && !closed_) {
        const int result = libdecor_ != nullptr ? dispatchLibdecor(*libdecorApi_, libdecor_, -1)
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

void WaylandWindow::bindGlobal(wl_registry* registry, std::uint32_t name, const char* interface,
                               std::uint32_t version) {
    const std::string_view iface(interface);
    const auto bind = [&](const wl_interface* type, std::uint32_t maxVersion) {
        return wl_registry_bind(registry, name, type, std::min(version, maxVersion));
    };
    if (iface == wl_compositor_interface.name && version >= 4) {
        compositor_ = static_cast<wl_compositor*>(bind(&wl_compositor_interface, 6));
    } else if (iface == "wp_color_manager_v1") {
        bindColorManager(registry, name, version);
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
        createTextInput();
        createDataDevice();
    } else if (iface == wl_data_device_manager_interface.name) {
        dataDeviceManager_ =
            static_cast<wl_data_device_manager*>(bind(&wl_data_device_manager_interface, 3));
        createDataDevice();
    } else if (iface == zwp_text_input_manager_v3_interface.name) {
        textInputManager_ =
            static_cast<zwp_text_input_manager_v3*>(bind(&zwp_text_input_manager_v3_interface, 1));
        createTextInput();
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

// --- Size, scale and events --------------------------------------------------------------------

void WaylandWindow::onCloseRequested() {
    closed_ = true;
    push(CloseRequestedEvent{});
}

void WaylandWindow::applyLogicalSize(std::uint32_t width, std::uint32_t height, Sizing sizing) {
    const std::uint32_t newWidth = width > 0 ? width : windowedWidth_;
    const std::uint32_t newHeight = height > 0 ? height : windowedHeight_;
    const bool changed = newWidth != logicalWidth_ || newHeight != logicalHeight_ || !configured_;
    logicalWidth_ = newWidth;
    logicalHeight_ = newHeight;
    sizing_ = sizing;
    if (sizing_ == Sizing::Windowed) {
        windowedWidth_ = logicalWidth_;
        windowedHeight_ = logicalHeight_;
    }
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
    textInputDirty_ = true;
    syncTextInput();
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
    pushAt(monotonicNanoseconds(), std::move(payload));
}

void WaylandWindow::pushAt(std::uint64_t timestamp, WindowEventPayload payload) {
    pending_.push_back(WindowEvent{timestamp, std::move(payload)});
}

std::uint64_t WaylandWindow::takeTimestamp(std::uint64_t& pendingTimestamp) noexcept {
    const std::uint64_t now = monotonicNanoseconds();
    const std::uint64_t candidate = pendingTimestamp;
    pendingTimestamp = 0;
    return candidate != 0 ? plausibleTimestamp(candidate, now) : now;
}

Result<void> WaylandWindow::dispatchPending() {
    if (libdecor_ != nullptr) {
        if (dispatchLibdecor(*libdecorApi_, libdecor_, 0) < 0 && errno != EINTR) {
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
    pumpClipboard();
    repeatKey(); // After the dispatch: a release that came meanwhile ends it.
    out.insert(out.end(), pending_.begin(), pending_.end());
    pending_.clear();
    return {};
}

WaylandWindow::~WaylandWindow() {
    destroyDisplayColor();
    destroyTextInput();
    destroyClipboard();
    destroyInput();
    destroyDecorations();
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

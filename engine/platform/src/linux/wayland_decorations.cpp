// SPDX-License-Identifier: Apache-2.0
// Wayland window decorations: xdg-shell + xdg-decoration server-side path, and runtime-loaded
// libdecor client-side fallback.

#include "linux/wayland_helpers.hpp"

#include <kagami/core/log.hpp>

#include <dlfcn.h>
#include <libdecor.h>
#include <wayland-client.h>
#include <xdg-decoration-unstable-v1-client-protocol.h>
#include <xdg-shell-client-protocol.h>

#include <algorithm>
#include <cstdlib>
#include <span>
#include <string_view>
#include <type_traits>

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
    decltype(&::libdecor_frame_set_fullscreen) frameSetFullscreen = nullptr;
    decltype(&::libdecor_frame_unset_fullscreen) frameUnsetFullscreen = nullptr;
    decltype(&::libdecor_configuration_get_content_size) configurationGetContentSize = nullptr;
    decltype(&::libdecor_configuration_get_window_state) configurationGetWindowState = nullptr;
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
            resolve(frameSetFullscreen, "libdecor_frame_set_fullscreen") &&
            resolve(frameUnsetFullscreen, "libdecor_frame_unset_fullscreen") &&
            resolve(configurationGetContentSize, "libdecor_configuration_get_content_size") &&
            resolve(configurationGetWindowState, "libdecor_configuration_get_window_state") &&
            resolve(stateNew, "libdecor_state_new") && resolve(stateFree, "libdecor_state_free");
        if (!ok) {
            return makeError(ErrorCode::Unsupported, "libdecor-0.so.0 lacks required symbols");
        }
        return {};
    }
};

void LibdecorApiDeleter::operator()(LibdecorApi* api) const noexcept {
    std::default_delete<LibdecorApi>{}(api);
}

int dispatchLibdecor(const LibdecorApi& api, libdecor* context, int timeoutMs) noexcept {
    return api.dispatch(context, timeoutMs);
}

WaylandWindow::Sizing WaylandWindow::sizingOf(bool fullscreen, bool maximized) noexcept {
    if (fullscreen) {
        return Sizing::Fullscreen;
    }
    return maximized ? Sizing::Maximized : Sizing::Windowed;
}

void WaylandWindow::createXdgToplevel() {
    static constexpr xdg_surface_listener kXdgSurfaceListener{
        .configure =
            [](void* data, xdg_surface* surface, std::uint32_t serial) {
                WaylandWindow* window = self(data);
                xdg_surface_ack_configure(surface, serial);
                window->applyLogicalSize(window->pendingWidth_, window->pendingHeight_,
                                         window->pendingSizing_);
                window->resizing_ = window->pendingResizing_;
                window->configured_ = true;
                ++window->configureCount_;
            },
    };
    static constexpr xdg_toplevel_listener kToplevelListener{
        .configure =
            [](void* data, xdg_toplevel*, std::int32_t width, std::int32_t height,
               wl_array* states) {
                self(data)->pendingWidth_ = static_cast<std::uint32_t>(std::max(width, 0));
                self(data)->pendingHeight_ = static_cast<std::uint32_t>(std::max(height, 0));
                const std::span set(static_cast<const std::uint32_t*>(states->data),
                                    states->size / sizeof(std::uint32_t));
                self(data)->pendingResizing_ =
                    std::ranges::contains(set, XDG_TOPLEVEL_STATE_RESIZING);
                self(data)->pendingSizing_ =
                    sizingOf(std::ranges::contains(set, XDG_TOPLEVEL_STATE_FULLSCREEN),
                             std::ranges::contains(set, XDG_TOPLEVEL_STATE_MAXIMIZED));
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
}

void WaylandWindow::onLibdecorConfigure(libdecor_frame* frame,
                                        libdecor_configuration* configuration) {
    libdecor_window_state states = LIBDECOR_WINDOW_STATE_NONE;
    libdecorApi_->configurationGetWindowState(configuration, &states);
    const Sizing sizing = sizingOf((states & LIBDECOR_WINDOW_STATE_FULLSCREEN) != 0,
                                   (states & LIBDECOR_WINDOW_STATE_MAXIMIZED) != 0);
    int width = 0;
    int height = 0;
    if (!libdecorApi_->configurationGetContentSize(configuration, frame, &width, &height) ||
        width <= 0 || height <= 0) {
        width = static_cast<int>(windowedWidth_);
        height = static_cast<int>(windowedHeight_);
    }
    // The viewport destination is double-buffered: set it before frameCommit's surface commit.
    applyLogicalSize(static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), sizing);
    libdecor_state* state = libdecorApi_->stateNew(width, height);
    libdecorApi_->frameCommit(frame, state, configuration);
    libdecorApi_->stateFree(state);
    configured_ = true;
    ++configureCount_;
}

Result<void> WaylandWindow::createLibdecorFrame() {
    libdecorApi_.reset(
        new LibdecorApi()); // NOLINT(cppcoreguidelines-owning-memory): custom deleter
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

void WaylandWindow::setFullscreen(bool fullscreen) {
    // Without an output the compositor takes the one that the window is on.
    if (libdecorFrame_ != nullptr) {
        if (fullscreen) {
            libdecorApi_->frameSetFullscreen(libdecorFrame_, nullptr);
        } else {
            libdecorApi_->frameUnsetFullscreen(libdecorFrame_);
        }
    } else if (fullscreen) {
        xdg_toplevel_set_fullscreen(toplevel_, nullptr);
    } else {
        xdg_toplevel_unset_fullscreen(toplevel_);
    }
}

void WaylandWindow::destroyDecorations() noexcept {
    destroyIf(toplevelDecoration_, zxdg_toplevel_decoration_v1_destroy);
    destroyIf(toplevel_, xdg_toplevel_destroy);
    destroyIf(xdgSurface_, xdg_surface_destroy);
    if (libdecorFrame_ != nullptr) {
        libdecorApi_->frameUnref(libdecorFrame_);
        libdecorFrame_ = nullptr;
    }
    if (libdecor_ != nullptr) {
        libdecorApi_->unref(libdecor_);
        libdecor_ = nullptr;
    }
}

} // namespace kagami::platform::detail

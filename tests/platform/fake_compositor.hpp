// SPDX-License-Identifier: Apache-2.0
#pragma once

// A Wayland compositor for tests of the window backend, on a thread of the test. It speaks only the
// parts of the protocols that the backend uses, over a private socket pair.

#include "linux/wayland_window.hpp"

#include <color-management-v1-server-protocol.h>
#include <doctest/doctest.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <text-input-unstable-v3-server-protocol.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server.h>
#include <xdg-decoration-unstable-v1-server-protocol.h>
#include <xdg-shell-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include <array>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace kagami::test {

using kagami::platform::detail::WaylandWindow;

enum class Description : std::uint8_t { Parametric, Failed, Icc, PqContainer, Sdr, FailedRefresh };

inline void destroy(wl_client* /*client*/, wl_resource* resource) {
    wl_resource_destroy(resource);
}
inline void ignoreString(wl_client* /*client*/, wl_resource* /*resource*/, const char* /*text*/) {}
inline void ignoreUint(wl_client* /*client*/, wl_resource* /*resource*/, std::uint32_t /*value*/) {}

// A private socket pair keeps this test independent of the desktop, Weston and a GPU.
class Compositor {
public:
    enum class ImeAction : std::uint8_t { None, Enter, Leave, Batch, StaleDone, MatchedDone };
    struct ImeState {
        std::string text;
        std::array<std::int32_t, 4> rect{};
        std::int32_t caret = 0;
        std::uint32_t commits = 0;
        std::uint32_t enables = 0;
        std::uint32_t disables = 0;
        std::uint32_t purpose = 0;
    };

    Compositor(std::uint32_t version, Description description, bool textInput = false)
        : display_(wl_display_create()), version_(version), description_(description) {
        REQUIRE(display_ != nullptr);
        std::array<int, 2> sockets{};
        REQUIRE(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()) == 0);
        REQUIRE(wl_client_create(display_, sockets[0]) != nullptr);
        // Set up the client's inherited socket before starting the server thread.
        // NOLINTNEXTLINE(concurrency-mt-unsafe): no server thread exists yet
        const char* previous = std::getenv("WAYLAND_SOCKET");
        if (previous != nullptr) {
            previousSocket_ = previous;
        }
        const auto socket = std::to_string(sockets[1]);
        // NOLINTNEXTLINE(concurrency-mt-unsafe): server thread starts below; it never reads env
        REQUIRE(setenv("WAYLAND_SOCKET", socket.c_str(), 1) == 0);
        addGlobal(&wl_compositor_interface, textInput ? 6 : 4, &compositorInterface());
        addGlobal(&xdg_wm_base_interface, 1, &shellInterface());
        addGlobal(&zxdg_decoration_manager_v1_interface, 1, &decorationManagerInterface());
        if (textInput) {
            addGlobal(&wl_seat_interface, 7, &seatInterface());
            addGlobal(&zwp_text_input_manager_v3_interface, 1, &textInputManagerInterface());
        } else {
            addGlobal(&wp_color_manager_v1_interface, static_cast<int>(version),
                      &managerInterface());
        }
        wake_ = eventfd(0, EFD_CLOEXEC);
        REQUIRE(wake_ >= 0);
        wakeSource_ = wl_event_loop_add_fd(wl_display_get_event_loop(display_), wake_,
                                           WL_EVENT_READABLE, wake, this);
        REQUIRE(wakeSource_ != nullptr);
        thread_ = std::thread([this] { wl_display_run(display_); });
    }

    ~Compositor() {
        stop_ = true;
        signal();
        thread_.join();
        wl_event_source_remove(wakeSource_);
        close(wake_);
        wl_display_destroy_clients(display_);
        wl_display_destroy(display_);
        if (previousSocket_) {
            // NOLINTNEXTLINE(concurrency-mt-unsafe): server thread has joined
            setenv("WAYLAND_SOCKET", previousSocket_->c_str(), 1);
        } else {
            // NOLINTNEXTLINE(concurrency-mt-unsafe): server thread has joined
            unsetenv("WAYLAND_SOCKET");
        }
    }
    Compositor(const Compositor&) = delete;
    Compositor& operator=(const Compositor&) = delete;
    Compositor(Compositor&&) = delete;
    Compositor& operator=(Compositor&&) = delete;

    void changePreferred() { signal(); }
    void resizeState(bool resizing) {
        run([&] {
            std::uint32_t state = XDG_TOPLEVEL_STATE_RESIZING;
            wl_array states{
                .size = resizing ? sizeof(state) : 0, .alloc = sizeof(state), .data = &state};
            xdg_toplevel_send_configure(toplevel_, 640, 480, &states);
            xdg_surface_send_configure(xdgSurface_, wl_display_next_serial(display_));
        });
    }
    /// Runs `task` on the server's thread and returns when it is done.
    void run(const std::function<void()>& task) {
        task_.store(&task);
        signal();
        task_.wait(&task);
    }
    /// A keyboard that repeats after 20 ms, 50 times a second.
    void focusKeyboard(const char* layout = "us", const char* variant = "intl") {
        run([&] {
            const std::unique_ptr<xkb_context, decltype(&xkb_context_unref)> context(
                xkb_context_new(XKB_CONTEXT_NO_FLAGS), xkb_context_unref);
            const xkb_rule_names names{.rules = nullptr,
                                       .model = nullptr,
                                       .layout = layout,
                                       .variant = variant,
                                       .options = nullptr};
            const std::unique_ptr<xkb_keymap, decltype(&xkb_keymap_unref)> keymap(
                xkb_keymap_new_from_names(context.get(), &names, XKB_KEYMAP_COMPILE_NO_FLAGS),
                xkb_keymap_unref);
            REQUIRE(keymap != nullptr);
            const std::unique_ptr<char, decltype(&std::free)> text(
                xkb_keymap_get_as_string(keymap.get(), XKB_KEYMAP_FORMAT_TEXT_V1), std::free);
            const std::size_t size = std::string_view(text.get()).size() + 1;
            const int fd = memfd_create("keymap", MFD_CLOEXEC);
            REQUIRE(fd >= 0);
            REQUIRE(write(fd, text.get(), size) == static_cast<ssize_t>(size));
            wl_keyboard_send_keymap(keyboard_, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd,
                                    static_cast<std::uint32_t>(size));
            close(fd);
            wl_keyboard_send_repeat_info(keyboard_, 50, 20);
            wl_array keys{};
            wl_keyboard_send_enter(keyboard_, 1, surface_, &keys);
        });
    }
    void sendKey(std::uint32_t key, bool pressed) {
        run([&] {
            wl_keyboard_send_key(keyboard_, 1, 0, key,
                                 pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
                                         : WL_KEYBOARD_KEY_STATE_RELEASED);
        });
    }
    void leaveKeyboard() {
        run([this] { wl_keyboard_send_leave(keyboard_, 1, surface_); });
    }
    void sendIme(ImeAction action) {
        imeAction_.store(action);
        signal();
        imeAction_.wait(action);
    }
    [[nodiscard]] ImeState imeState() const {
        const std::scoped_lock lock(imeMutex_);
        return imeState_;
    }
    /// For run(), as all of them.
    [[nodiscard]] wl_display* display() const { return display_; }
    [[nodiscard]] wl_resource* surface() const { return surface_; }
    [[nodiscard]] wl_resource* keyboard() const { return keyboard_; }
    [[nodiscard]] wl_resource* pointer() const { return pointer_; }
    [[nodiscard]] unsigned queries() const { return queries_.load(); }
    [[nodiscard]] unsigned parametricQueries() const { return parametricQueries_.load(); }
    [[nodiscard]] unsigned informationQueries() const { return informationQueries_.load(); }
    [[nodiscard]] unsigned forbiddenRequests() const { return forbiddenRequests_.load(); }

private:
    static Compositor& owner(wl_resource* resource) {
        return *static_cast<Compositor*>(wl_resource_get_user_data(resource));
    }
    void signal() const {
        const std::uint64_t one = 1;
        REQUIRE(write(wake_, &one, sizeof(one)) == static_cast<ssize_t>(sizeof(one)));
    }
    static int wake(int fd, std::uint32_t /*events*/, void* data) {
        auto& server = *static_cast<Compositor*>(data);
        std::uint64_t value = 0;
        REQUIRE(read(fd, &value, sizeof(value)) == static_cast<ssize_t>(sizeof(value)));
        if (server.stop_) {
            wl_display_terminate(server.display_);
        } else if (const auto action = server.imeAction_.load(); action != ImeAction::None) {
            server.handleImeAction(action);
            server.imeAction_.store(ImeAction::None);
            server.imeAction_.notify_one();
        } else if (const auto* task = server.task_.load(); task != nullptr) {
            (*task)();
            wl_display_flush_clients(server.display_);
            server.task_.store(nullptr);
            server.task_.notify_one();
        } else {
            server.changed_ = true;
            if (server.version_ >= 2) {
                wp_color_management_surface_feedback_v1_send_preferred_changed2(server.feedback_, 0,
                                                                                2);
            } else {
                wp_color_management_surface_feedback_v1_send_preferred_changed(server.feedback_, 2);
            }
            wl_display_flush_clients(server.display_);
        }
        return 0;
    }
    wl_resource* resource(wl_client* client, const wl_interface* type, std::uint32_t id,
                          const void* implementation, int version = 1) {
        auto* result = wl_resource_create(client, type, version, id);
        REQUIRE(result != nullptr);
        wl_resource_set_implementation(result, implementation, this, nullptr);
        return result;
    }
    struct Global {
        Compositor* server;
        const wl_interface* type;
        const void* implementation;
    };
    void addGlobal(const wl_interface* type, int version, const void* implementation) {
        auto& entry = globals_[globalCount_++];
        entry = {this, type, implementation};
        REQUIRE(wl_global_create(
                    display_, type, version, &entry,
                    [](wl_client* client, void* data, std::uint32_t v, std::uint32_t id) {
                        const auto& global = *static_cast<Global*>(data);
                        auto* result = global.server->resource(
                            client, global.type, id, global.implementation, static_cast<int>(v));
                        if (global.type == &wp_color_manager_v1_interface) {
                            if (global.server->description_ != Description::Icc) {
                                wp_color_manager_v1_send_supported_feature(
                                    result, WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC);
                            }
                            wp_color_manager_v1_send_done(result);
                        } else if (global.type == &wl_seat_interface) {
                            wl_seat_send_capabilities(result, WL_SEAT_CAPABILITY_KEYBOARD |
                                                                  WL_SEAT_CAPABILITY_POINTER);
                        }
                    }) != nullptr);
    }
    static const struct wl_compositor_interface& compositorInterface() {
        static const auto interface = [] {
            struct wl_compositor_interface value{};
            value.create_surface = [](wl_client* client, wl_resource* parent, std::uint32_t id) {
                static const auto surfaceInterface = [] {
                    struct wl_surface_interface surface{};
                    surface.destroy = destroy;
                    surface.commit = [](wl_client*, wl_resource*) {};
                    surface.set_buffer_scale = [](wl_client*, wl_resource*, std::int32_t) {};
                    return surface;
                }();
                auto& server = owner(parent);
                const int version = wl_resource_get_version(parent);
                server.surface_ =
                    server.resource(client, &wl_surface_interface, id, &surfaceInterface, version);
                if (version >= WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION) {
                    wl_surface_send_preferred_buffer_scale(server.surface_, 2);
                }
            };
            return value;
        }();
        return interface;
    }
    void handleImeAction(ImeAction action) {
        switch (action) {
        case ImeAction::Enter:
            zwp_text_input_v3_send_enter(ime_, surface_);
            break;
        case ImeAction::Leave:
            zwp_text_input_v3_send_leave(ime_, surface_);
            break;
        case ImeAction::Batch:
            // Wire ordering is intentionally different from the order required at done.
            zwp_text_input_v3_send_preedit_string(ime_, "候", 0, 3);
            zwp_text_input_v3_send_commit_string(ime_, "中文输入");
            zwp_text_input_v3_send_delete_surrounding_text(ime_, 3, 3);
            break;
        case ImeAction::StaleDone:
            zwp_text_input_v3_send_done(ime_, imeState_.commits - 1);
            break;
        case ImeAction::MatchedDone:
            zwp_text_input_v3_send_done(ime_, imeState_.commits);
            break;
        case ImeAction::None:
            break;
        }
        wl_display_flush_clients(display_);
    }
    static const struct wl_seat_interface& seatInterface() {
        static const auto interface = [] {
            struct wl_seat_interface seat{};
            seat.release = destroy;
            seat.get_keyboard = [](wl_client* client, wl_resource* parent, std::uint32_t id) {
                static const struct wl_keyboard_interface kKeyboard{.release = destroy};
                auto& server = owner(parent);
                server.keyboard_ = server.resource(client, &wl_keyboard_interface, id, &kKeyboard,
                                                   wl_resource_get_version(parent));
            };
            seat.get_pointer = [](wl_client* client, wl_resource* parent, std::uint32_t id) {
                static const struct wl_pointer_interface kPointer{.set_cursor = nullptr,
                                                                  .release = destroy};
                auto& server = owner(parent);
                server.pointer_ = server.resource(client, &wl_pointer_interface, id, &kPointer,
                                                  wl_resource_get_version(parent));
            };
            return seat;
        }();
        return interface;
    }
    static const struct zwp_text_input_manager_v3_interface& textInputManagerInterface() {
        static const struct zwp_text_input_manager_v3_interface kManager{
            .destroy = destroy,
            .get_text_input =
                [](wl_client* client, wl_resource* parent, std::uint32_t id, wl_resource*) {
                    static const struct zwp_text_input_v3_interface kTextInput{
                        .destroy = destroy,
                        .enable =
                            [](wl_client*, wl_resource* r) {
                                auto& server = owner(r);
                                const std::scoped_lock lock(server.imeMutex_);
                                ++server.imeState_.enables;
                            },
                        .disable =
                            [](wl_client*, wl_resource* r) {
                                auto& server = owner(r);
                                const std::scoped_lock lock(server.imeMutex_);
                                ++server.imeState_.disables;
                            },
                        .set_surrounding_text =
                            [](wl_client*, wl_resource* r, const char* text, std::int32_t cursor,
                               std::int32_t anchor) {
                                auto& server = owner(r);
                                const std::scoped_lock lock(server.imeMutex_);
                                CHECK(cursor == anchor);
                                server.imeState_.text = text;
                                server.imeState_.caret = cursor;
                            },
                        .set_text_change_cause = ignoreUint,
                        .set_content_type =
                            [](wl_client*, wl_resource* r, std::uint32_t, std::uint32_t purpose) {
                                auto& server = owner(r);
                                const std::scoped_lock lock(server.imeMutex_);
                                server.imeState_.purpose = purpose;
                            },
                        .set_cursor_rectangle =
                            [](wl_client*, wl_resource* r, std::int32_t x, std::int32_t y,
                               std::int32_t w, std::int32_t h) {
                                auto& server = owner(r);
                                const std::scoped_lock lock(server.imeMutex_);
                                server.imeState_.rect = {x, y, w, h};
                            },
                        .commit =
                            [](wl_client*, wl_resource* r) {
                                auto& server = owner(r);
                                const std::scoped_lock lock(server.imeMutex_);
                                ++server.imeState_.commits;
                            },
                    };
                    auto& server = owner(parent);
                    server.ime_ =
                        server.resource(client, &zwp_text_input_v3_interface, id, &kTextInput);
                },
        };
        return kManager;
    }
    static const struct xdg_wm_base_interface& shellInterface() {
        static const auto interface = [] {
            struct xdg_wm_base_interface value{};
            value.destroy = destroy;
            value.get_xdg_surface = [](wl_client* client, wl_resource* parent, std::uint32_t id,
                                       wl_resource*) {
                static const auto surfaceInterface = [] {
                    struct xdg_surface_interface surface{};
                    surface.destroy = destroy;
                    surface.ack_configure = ignoreUint;
                    surface.get_toplevel = [](wl_client* c, wl_resource* s, std::uint32_t i) {
                        static const auto toplevelInterface = [] {
                            struct xdg_toplevel_interface top{};
                            top.destroy = destroy;
                            top.set_title = ignoreString;
                            top.set_app_id = ignoreString;
                            return top;
                        }();
                        auto* top =
                            owner(s).resource(c, &xdg_toplevel_interface, i, &toplevelInterface);
                        wl_array states{};
                        xdg_toplevel_send_configure(top, 640, 480, &states);
                        xdg_surface_send_configure(s, wl_display_next_serial(owner(s).display_));
                        owner(s).toplevel_ = top;
                        owner(s).xdgSurface_ = s;
                    };
                    return surface;
                }();
                owner(parent).resource(client, &xdg_surface_interface, id, &surfaceInterface);
            };
            return value;
        }();
        return interface;
    }
    static const struct zxdg_decoration_manager_v1_interface& decorationManagerInterface() {
        static const auto interface = [] {
            struct zxdg_decoration_manager_v1_interface value{};
            value.destroy = destroy;
            value.get_toplevel_decoration = [](wl_client* c, wl_resource* p, std::uint32_t id,
                                               wl_resource*) {
                static const auto decorationInterface = [] {
                    struct zxdg_toplevel_decoration_v1_interface decoration{};
                    decoration.destroy = destroy;
                    decoration.set_mode = ignoreUint;
                    return decoration;
                }();
                auto* result = owner(p).resource(c, &zxdg_toplevel_decoration_v1_interface, id,
                                                 &decorationInterface);
                zxdg_toplevel_decoration_v1_send_configure(
                    result, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
            };
            return value;
        }();
        return interface;
    }
    static const struct wp_color_manager_v1_interface& managerInterface() {
        static const auto interface = [] {
            struct wp_color_manager_v1_interface value{};
            value.destroy = destroy;
            value.get_surface = [](wl_client*, wl_resource* parent, std::uint32_t, wl_resource*) {
                ++owner(parent).forbiddenRequests_;
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): Wayland API; fixed format
                wl_resource_post_error(parent, 0, "client must not own WSI color state");
            };
            value.get_surface_feedback = [](wl_client* c, wl_resource* p, std::uint32_t id,
                                            wl_resource*) {
                static const auto feedbackInterface = [] {
                    struct wp_color_management_surface_feedback_v1_interface feedback{};
                    feedback.destroy = destroy;
                    feedback.get_preferred = [](wl_client* client, wl_resource* parent,
                                                std::uint32_t i) {
                        owner(parent).describe(client, parent, i);
                    };
                    feedback.get_preferred_parametric = [](wl_client* client, wl_resource* parent,
                                                           std::uint32_t i) {
                        ++owner(parent).parametricQueries_;
                        owner(parent).describe(client, parent, i);
                    };
                    return feedback;
                }();
                auto& server = owner(p);
                server.feedback_ =
                    server.resource(c, &wp_color_management_surface_feedback_v1_interface, id,
                                    &feedbackInterface, wl_resource_get_version(p));
            };
            return value;
        }();
        return interface;
    }
    void describe(wl_client* client, wl_resource* parent, std::uint32_t id) {
        ++queries_;
        static const struct wp_image_description_v1_interface kInterface{
            .destroy = destroy,
            .get_information =
                [](wl_client* c, wl_resource* p, std::uint32_t i) {
                    auto& server = owner(p);
                    if (server.pendingDescription_ == p) {
                        ++server.forbiddenRequests_;
                        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fixed protocol error
                        wl_resource_post_error(p, WP_IMAGE_DESCRIPTION_V1_ERROR_NOT_READY,
                                               "get_information before ready");
                        return;
                    }
                    ++server.informationQueries_;
                    auto* info =
                        server.resource(c, &wp_image_description_info_v1_interface, i, nullptr);
                    server.sendInformation(info);
                    wp_image_description_info_v1_send_done(info);
                    wl_resource_destroy(info);
                },
        };
        auto* result = resource(client, &wp_image_description_v1_interface, id, &kInterface,
                                wl_resource_get_version(parent));
        if (description_ == Description::Failed ||
            (description_ == Description::FailedRefresh && changed_)) {
            wp_image_description_v1_send_failed(result, WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED,
                                                "mock failure");
        } else {
            pendingDescription_ = result;
            wl_event_loop_add_idle(
                wl_display_get_event_loop(display_),
                [](void* data) {
                    auto& server = *static_cast<Compositor*>(data);
                    auto* description = server.pendingDescription_;
                    server.pendingDescription_ = nullptr;
                    if (server.version_ >= 2) {
                        wp_image_description_v1_send_ready2(description, 0, 1);
                    } else {
                        wp_image_description_v1_send_ready(description, 1);
                    }
                },
                this);
        }
    }
    void sendInformation(wl_resource* info) const {
        if (description_ == Description::Icc) {
            const int fd = eventfd(0, EFD_CLOEXEC);
            REQUIRE(fd >= 0);
            wp_image_description_info_v1_send_icc_file(info, fd, 0);
            close(fd);
            return;
        }
        // Target events deliberately precede encoding events: wire order has no priority.
        if (description_ == Description::Parametric || description_ == Description::FailedRefresh) {
            wp_image_description_info_v1_send_target_max_cll(info, changed_ ? 0 : 1200);
            wp_image_description_info_v1_send_target_luminance(info, 50, changed_ ? 600 : 1000);
            wp_image_description_info_v1_send_target_primaries(info, 680000, 320000, 265000, 690000,
                                                               150000, 60000, 312700, 329000);
        }
        const bool sdr = description_ == Description::Sdr;
        wp_image_description_info_v1_send_luminances(info, 10, sdr ? 250 : 10000, 203);
        wp_image_description_info_v1_send_tf_named(
            info, sdr ? WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB
                      : WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
    }

    std::atomic<unsigned> queries_ = 0;
    std::atomic<unsigned> parametricQueries_ = 0;
    std::atomic<unsigned> informationQueries_ = 0;
    std::atomic<unsigned> forbiddenRequests_ = 0;
    wl_display* display_ = nullptr;
    wl_resource* feedback_ = nullptr;
    wl_resource* pendingDescription_ = nullptr;
    wl_event_source* wakeSource_ = nullptr;
    wl_resource* surface_ = nullptr;
    wl_resource* ime_ = nullptr;
    wl_resource* keyboard_ = nullptr;
    wl_resource* pointer_ = nullptr;
    wl_resource* toplevel_ = nullptr;
    wl_resource* xdgSurface_ = nullptr;
    std::atomic<const std::function<void()>*> task_ = nullptr;
    std::atomic<ImeAction> imeAction_ = ImeAction::None;
    mutable std::mutex imeMutex_;
    ImeState imeState_;
    std::array<Global, 5> globals_{};
    std::size_t globalCount_ = 0;
    std::optional<std::string> previousSocket_;
    std::thread thread_;
    std::atomic<bool> stop_ = false;
    int wake_ = -1;
    std::uint32_t version_;
    Description description_;
    bool changed_ = false;
};

inline void drain(WaylandWindow& window) {
    // First roundtrip delivers ready; the second delivers the requested information.
    REQUIRE(wl_display_roundtrip(window.display()) >= 0);
    REQUIRE(wl_display_roundtrip(window.display()) >= 0);
}

} // namespace kagami::test

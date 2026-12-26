// SPDX-License-Identifier: Apache-2.0
#include "linux/wayland_window.hpp"
#include "scratch_dir.hpp"

#include <kagami/render_2d/ui.hpp>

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

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

namespace {
using kagami::platform::detail::WaylandWindow;
enum class Description : std::uint8_t { Parametric, Failed, Icc, PqContainer, Sdr, FailedRefresh };

void destroy(wl_client* /*client*/, wl_resource* resource) {
    wl_resource_destroy(resource);
}
void ignoreString(wl_client* /*client*/, wl_resource* /*resource*/, const char* /*text*/) {}
void ignoreUint(wl_client* /*client*/, wl_resource* /*resource*/, std::uint32_t /*value*/) {}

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
    /// A keyboard with the layout "us(intl)" that repeats after 20 ms, 50 times a second.
    void focusKeyboard() {
        run([this] {
            const std::unique_ptr<xkb_context, decltype(&xkb_context_unref)> context(
                xkb_context_new(XKB_CONTEXT_NO_FLAGS), xkb_context_unref);
            const xkb_rule_names names{.rules = nullptr,
                                       .model = nullptr,
                                       .layout = "us",
                                       .variant = "intl",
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
                            wl_seat_send_capabilities(result, WL_SEAT_CAPABILITY_KEYBOARD);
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

void drain(WaylandWindow& window) {
    // First roundtrip delivers ready; the second delivers the requested information.
    REQUIRE(wl_display_roundtrip(window.display()) >= 0);
    REQUIRE(wl_display_roundtrip(window.display()) >= 0);
}
} // namespace

TEST_CASE("Wayland ends interactive resize even when the extent stays the same") {
    Compositor compositor(1, Description::Parametric);
    auto window = WaylandWindow::create({});
    REQUIRE(window.has_value());
    drain(**window);
    CHECK_FALSE((*window)->interactivelyResizing());
    const auto extent = (*window)->framebufferExtent();

    compositor.resizeState(true);
    drain(**window);
    CHECK((*window)->interactivelyResizing());
    CHECK((*window)->framebufferExtent() == extent);

    compositor.resizeState(false);
    drain(**window);
    CHECK_FALSE((*window)->interactivelyResizing());
    CHECK((*window)->framebufferExtent() == extent);
}

TEST_CASE("Wayland display feedback is read-only and supports protocol v1 and v2") {
    for (const auto version : {1U, 2U}) {
        Compositor compositor(version, Description::Parametric);
        auto window = WaylandWindow::create({});
        REQUIRE(window.has_value());
        drain(**window);
        auto color = (*window)->displayColorInfo();
        CHECK(color.source == kagami::platform::DisplayColorSource::Wayland);
        CHECK(color.peakNits == 1200);
        CHECK(color.minNits == doctest::Approx(0.005));
        CHECK(color.referenceNits == 203);
        REQUIRE(color.primaries.has_value());
        if (color.primaries) {
            CHECK(color.primaries->red.x == doctest::Approx(0.68));
        }
        CHECK(color.primaries->white.y == doctest::Approx(0.329));
        CHECK(compositor.queries() == 1);
        CHECK(compositor.parametricQueries() == 1);
        std::vector<kagami::platform::WindowEvent> events;
        REQUIRE((*window)->pollEvents(events).has_value());
        CHECK(std::count_if(events.begin(), events.end(), [](const auto& event) {
                  return std::holds_alternative<kagami::platform::DisplayColorChanged>(
                      event.payload);
              }) == 1);
        compositor.changePreferred();
        // Synchronize with the server's wakeup before requesting the updated information.
        for (int i = 0; i < 10 && (*window)->displayColorInfo().peakNits != 600; ++i) {
            drain(**window);
        }
        CHECK((*window)->displayColorInfo().peakNits == 600);
        CHECK(compositor.queries() == 2);
        CHECK(compositor.forbiddenRequests() == 0);
    }
}

TEST_CASE("Wayland failed and ICC-only descriptions retain the defaults") {
    for (const auto description : {Description::Failed, Description::Icc}) {
        // NOLINTNEXTLINE(misc-const-correctness): server callbacks mutate the live fixture
        Compositor compositor(2, description);
        auto window = WaylandWindow::create({});
        REQUIRE(window.has_value());
        drain(**window);
        const auto color = (*window)->displayColorInfo();
        CHECK(color.source == kagami::platform::DisplayColorSource::Default);
        CHECK(color.peakNits == kagami::platform::DisplayColorInfo{}.peakNits);
        CHECK_FALSE(color.primaries.has_value());
        CHECK(compositor.informationQueries() == (description == Description::Failed ? 0 : 1));
        CHECK(compositor.parametricQueries() == (description == Description::Icc ? 0 : 1));
        CHECK(compositor.forbiddenRequests() == 0);
    }
}

TEST_CASE("Wayland encoding luminance is a fallback only for non-PQ descriptions") {
    for (const auto description : {Description::PqContainer, Description::Sdr}) {
        // NOLINTNEXTLINE(misc-const-correctness): server callbacks mutate the live fixture
        Compositor compositor(2, description);
        auto window = WaylandWindow::create({});
        REQUIRE(window.has_value());
        drain(**window);
        CHECK((*window)->displayColorInfo().peakNits ==
              (description == Description::Sdr ? 250
                                               : kagami::platform::DisplayColorInfo{}.peakNits));
        CHECK(compositor.forbiddenRequests() == 0);
    }
}

TEST_CASE("Wayland failed refresh retains the last good display information") {
    for (const auto version : {1U, 2U}) {
        Compositor compositor(version, Description::FailedRefresh);
        auto window = WaylandWindow::create({});
        REQUIRE(window.has_value());
        drain(**window);
        REQUIRE((*window)->displayColorInfo().peakNits == 1200);
        std::vector<kagami::platform::WindowEvent> events;
        REQUIRE((*window)->pollEvents(events).has_value());
        compositor.changePreferred();
        for (int i = 0; i < 10; ++i) {
            drain(**window);
        }
        CHECK(compositor.queries() == 2);
        CHECK(compositor.informationQueries() == 1);
        const auto color = (*window)->displayColorInfo();
        CHECK(color.peakNits == 1200);
        CHECK(color.minNits == doctest::Approx(0.005));
        CHECK(color.referenceNits == 203);
        CHECK(color.source == kagami::platform::DisplayColorSource::Wayland);
        REQUIRE(color.primaries.has_value());
        if (color.primaries) {
            CHECK(color.primaries->red.x == doctest::Approx(0.68));
        }
        events.clear();
        REQUIRE((*window)->pollEvents(events).has_value());
        CHECK(std::ranges::none_of(events, [](const auto& event) {
            return std::holds_alternative<kagami::platform::DisplayColorChanged>(event.payload);
        }));
        CHECK(compositor.forbiddenRequests() == 0);
    }
}

TEST_CASE("Wayland text input batches events and resumes output only at the matching serial") {
    using namespace kagami::platform;
    using Action = Compositor::ImeAction;
    Compositor compositor(1, Description::Parametric, true);
    auto window = WaylandWindow::create({});
    REQUIRE(window.has_value());
    drain(**window);
    CHECK((*window)->contentScale() == 2.0);

    TextInputState state{.enabled = true,
                         .cursorRect = {12, 16, 8, 20},
                         .purpose = TextInputPurpose::Number,
                         .surroundingText = {},
                         .caret = 3000};
    for (int i = 0; i < 2000; ++i) {
        state.surroundingText += "字";
    }
    (*window)->setTextInput(state);
    drain(**window);
    CHECK(compositor.imeState().commits == 0);

    compositor.sendIme(Action::Enter);
    drain(**window);
    const auto initial = compositor.imeState();
    CHECK(initial.enables == 1);
    CHECK(initial.commits == 1);
    CHECK(initial.purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NUMBER);
    CHECK((initial.rect == std::array<std::int32_t, 4>{6, 8, 4, 10}));
    CHECK(initial.text.size() == 3999);
    CHECK(initial.text.starts_with("字"));
    CHECK(initial.text.ends_with("字"));
    CHECK(initial.caret == 1998);

    std::vector<WindowEvent> events;
    const auto pollIme = [&] {
        drain(**window);
        events.clear();
        REQUIRE((*window)->pollEvents(events).has_value());
        std::vector<TextInputEvent> result;
        for (const auto& event : events) {
            if (const auto* text = std::get_if<TextInputEvent>(&event.payload)) {
                result.push_back(*text);
            }
        }
        return result;
    };
    compositor.sendIme(Action::Batch);
    CHECK(pollIme().empty());

    compositor.sendIme(Action::StaleDone);
    const auto edits = pollIme();
    REQUIRE(edits.size() == 3);
    const auto* deletion = std::get_if<DeleteSurrounding>(&edits[0].change);
    REQUIRE(deletion != nullptr);
    CHECK(deletion->beforeBytes == 3);
    CHECK(deletion->afterBytes == 3);
    const auto* commit = std::get_if<Commit>(&edits[1].change);
    REQUIRE(commit != nullptr);
    CHECK(commit->utf8 == "中文输入");
    const auto* preedit = std::get_if<Preedit>(&edits[2].change);
    REQUIRE(preedit != nullptr);
    CHECK(preedit->utf8 == "候");
    CHECK(preedit->cursorBegin == 0);
    CHECK(preedit->cursorEnd == 3);

    state.cursorRect.x = 20;
    (*window)->setTextInput(state);
    state.cursorRect.x = 24;
    (*window)->setTextInput(state);
    drain(**window);
    CHECK(compositor.imeState().commits == 1);
    compositor.sendIme(Action::MatchedDone);
    const auto cleared = pollIme();
    REQUIRE(cleared.size() == 1);
    const auto* empty = std::get_if<Preedit>(&cleared[0].change);
    REQUIRE(empty != nullptr);
    CHECK(empty->utf8.empty());
    CHECK(empty->cursorBegin == -1);
    CHECK(empty->cursorEnd == -1);
    CHECK(compositor.imeState().commits == 2);
    CHECK(compositor.imeState().rect[0] == 12);

    state.purpose = TextInputPurpose::Password;
    (*window)->setTextInput(state);
    drain(**window);
    CHECK(compositor.imeState().commits == 3);
    CHECK(compositor.imeState().text.empty());
    compositor.sendIme(Action::Leave);
    drain(**window);
    CHECK(compositor.imeState().disables == 1);
    CHECK(compositor.imeState().commits == 4);

    compositor.sendIme(Action::Enter);
    drain(**window);
    CHECK(compositor.imeState().enables == 2);
    state.enabled = false;
    (*window)->setTextInput(state);
    drain(**window);
    CHECK(compositor.imeState().disables == 2);
    CHECK(compositor.imeState().commits == 6);
}

TEST_CASE("Wayland keyboard repeats held keys and composes dead keys") {
    using namespace kagami::platform;
    constexpr std::uint32_t kKeyE = 18;
    constexpr std::uint32_t kKeyApostrophe = 40; // dead_acute in us(intl)
    constexpr std::uint32_t kKeyLeftShift = 42;
    const kagami::test::ScratchDir scratch("wayland-compose");
    const auto compose = scratch.path() / "Compose";
    std::ofstream(compose) << "<dead_acute> <e> : \"\u00e9\" eacute\n";
    // NOLINTNEXTLINE(concurrency-mt-unsafe): no server thread exists yet
    REQUIRE(setenv("XCOMPOSEFILE", compose.c_str(), 1) == 0);
    Compositor compositor(1, Description::Parametric, true);
    auto window = WaylandWindow::create({});
    REQUIRE(window.has_value());
    drain(**window);
    compositor.focusKeyboard();

    int presses = 0;
    int repeats = 0;
    std::string text;
    const auto poll = [&] {
        std::vector<WindowEvent> events;
        drain(**window);
        REQUIRE((*window)->pollEvents(events).has_value());
        for (const WindowEvent& event : events) {
            if (const auto* key = std::get_if<KeyEvent>(&event.payload)) {
                presses += key->pressed ? 1 : 0;
            } else if (const auto* repeat = std::get_if<KeyRepeatEvent>(&event.payload)) {
                CHECK(repeat->key == KeyCode::E);
                ++repeats;
            } else if (const auto* typed = std::get_if<TextEvent>(&event.payload)) {
                text += typed->utf8.data();
            }
        }
    };
    const auto pollFor = [&](std::chrono::milliseconds time) {
        const auto end = std::chrono::steady_clock::now() + time;
        while (std::chrono::steady_clock::now() < end) {
            poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    compositor.sendKey(kKeyE, true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (repeats < 3 && std::chrono::steady_clock::now() < deadline) {
        poll();
    }
    CHECK(presses == 1);
    REQUIRE(repeats >= 3);
    CHECK(text == std::string(static_cast<std::size_t>(repeats) + 1, 'e'));

    // The release ends it, and a modifier never repeats.
    compositor.sendKey(kKeyE, false);
    compositor.sendKey(kKeyLeftShift, true);
    compositor.sendKey(kKeyLeftShift, false);
    poll();
    const int before = repeats;
    pollFor(std::chrono::milliseconds(80));
    CHECK(repeats == before);

    // So does the loss of focus.
    compositor.sendKey(kKeyE, true);
    compositor.leaveKeyboard();
    poll();
    pollFor(std::chrono::milliseconds(80));
    CHECK(repeats == before);

    compositor.focusKeyboard();
    text.clear();
    for (const std::uint32_t key : {kKeyApostrophe, kKeyE}) {
        compositor.sendKey(key, true);
        compositor.sendKey(key, false);
    }
    poll();
    CHECK(text == "\u00e9");
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the server thread never reads the environment
    unsetenv("XCOMPOSEFILE");
}

TEST_CASE("Wayland input method edits a UI text field and settles") {
    using namespace kagami::platform;
    using kagami::render_2d::UiKind;
    using Action = Compositor::ImeAction;
    Compositor compositor(1, Description::Parametric, true);
    auto window = WaylandWindow::create({});
    REQUIRE(window.has_value());
    drain(**window);

    std::ifstream file(std::filesystem::path(KAGAMI_FONT_DIR) / "NotoSansSC-Regular.otf",
                       std::ios::binary);
    const std::vector<char> bytes{std::istreambuf_iterator<char>(file), {}};
    kagami::render_2d::FontLibrary fonts;
    const std::array chain{fonts.addFont(std::as_bytes(std::span(bytes))).value()};
    kagami::render_2d::UiTree tree(fonts, chain, 4);
    const auto root = tree.add({}, {.id = "root"}).value();
    const auto field =
        tree.add(root, {.kind = UiKind::TextField, .id = "name", .width = 300, .height = 40})
            .value();
    tree.layout({1280, 960, 2.0});
    CHECK(tree.route(KeyEvent{.key = KeyCode::Tab, .pressed = true}));
    CHECK(tree.route(TextInputEvent{Commit{"你好"}}));

    // The frame loop of an app: events to the tree, then its text state back to the window.
    const auto frame = [&] {
        drain(**window);
        std::vector<WindowEvent> events;
        REQUIRE((*window)->pollEvents(events).has_value());
        for (const auto& event : events) {
            tree.route(event.payload);
        }
        tree.layout({1280, 960, 2.0});
        if (const auto state = tree.takeTextInputState()) {
            (*window)->setTextInput(*state);
        }
        drain(**window);
    };
    compositor.sendIme(Action::Enter);
    frame();
    CHECK(compositor.imeState().text == "你好");
    CHECK(compositor.imeState().caret == 6);

    compositor.sendIme(Action::Batch);
    compositor.sendIme(Action::MatchedDone);
    frame();
    CHECK(tree.describe(field)->text == "你中文输入");
    CHECK(compositor.imeState().text == "你中文输入"); // Without the preedit.
    CHECK(compositor.imeState().caret == 15);
    compositor.sendIme(Action::MatchedDone); // Ends the composition.
    frame();

    // An input method that answers every commit with an empty `done` must not get another commit.
    const auto settled = compositor.imeState().commits;
    for (int i = 0; i < 4; ++i) {
        compositor.sendIme(Action::MatchedDone);
        frame();
    }
    CHECK(compositor.imeState().commits == settled);
    CHECK(tree.describe(field)->text == "你中文输入");
}

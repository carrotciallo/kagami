// SPDX-License-Identifier: Apache-2.0
#include "linux/wayland_window.hpp"

#include <color-management-v1-server-protocol.h>
#include <doctest/doctest.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server.h>
#include <xdg-decoration-unstable-v1-server-protocol.h>
#include <xdg-shell-server-protocol.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <optional>
#include <string>
#include <thread>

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
    Compositor(std::uint32_t version, Description description)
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
        addGlobal(&wl_compositor_interface, 4, &compositorInterface());
        addGlobal(&xdg_wm_base_interface, 1, &shellInterface());
        addGlobal(&zxdg_decoration_manager_v1_interface, 1, &decorationManagerInterface());
        addGlobal(&wp_color_manager_v1_interface, static_cast<int>(version), &managerInterface());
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
                    return surface;
                }();
                owner(parent).resource(client, &wl_surface_interface, id, &surfaceInterface, 4);
            };
            return value;
        }();
        return interface;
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
                        xdg_surface_send_configure(s, 1);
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
    std::array<Global, 4> globals_{};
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

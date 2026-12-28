// SPDX-License-Identifier: Apache-2.0
// Copy, paste, dropped files and cursor shapes of the Wayland window against a compositor inside
// the test.
#include "fake_compositor.hpp"
#include "linux/wayland_window.hpp"

#include <cursor-shape-v1-server-protocol.h>
#include <doctest/doctest.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using kagami::platform::CursorShape;
using kagami::platform::FileDropEvent;
using kagami::platform::PasteEvent;
using kagami::platform::WindowEvent;
using kagami::platform::detail::WaylandWindow;
using kagami::test::Compositor;
using kagami::test::Description;
using kagami::test::destroy;

namespace {

/// The clipboard and the cursors of a compositor.
class Desktop {
public:
    explicit Desktop(Compositor& compositor) : compositor_(&compositor) {
        compositor.run([&] {
            REQUIRE(wl_global_create(compositor.display(), &wl_data_device_manager_interface, 3,
                                     this, bindData) != nullptr);
            REQUIRE(wl_global_create(compositor.display(), &wp_cursor_shape_manager_v1_interface, 1,
                                     this, bindShapes) != nullptr);
        });
    }

    /// Another client copies `text`, offered as each of `types`.
    void offer(std::vector<const char*> types) {
        compositor_->run([&] {
            wl_resource* offered = create(wl_resource_get_client(device_), &wl_data_offer_interface,
                                          3, 0, &offerInterface(), *this);
            ++state_.offers;
            wl_data_device_send_data_offer(device_, offered);
            for (const char* type : types) {
                wl_data_offer_send_offer(offered, type);
            }
            wl_data_device_send_selection(device_, offered);
        });
    }
    /// Another client drags data of `types` to a place in the window.
    void drag(std::vector<const char*> types, double x, double y) {
        compositor_->run([&] {
            wl_resource* offered = create(wl_resource_get_client(device_), &wl_data_offer_interface,
                                          3, 0, &offerInterface(), *this);
            ++state_.offers;
            wl_data_device_send_data_offer(device_, offered);
            for (const char* type : types) {
                wl_data_offer_send_offer(offered, type);
            }
            wl_data_device_send_enter(device_, 11, compositor_->surface(), 0, 0, offered);
            wl_data_device_send_motion(device_, 0, wl_fixed_from_double(x),
                                       wl_fixed_from_double(y));
        });
    }
    void drop() {
        compositor_->run([&] {
            wl_data_device_send_drop(device_);
            wl_data_device_send_leave(device_);
        });
    }
    /// Another client pastes; returns the end it reads.
    int receive() {
        std::array<int, 2> ends{};
        REQUIRE(pipe2(ends.data(), O_CLOEXEC) == 0);
        compositor_->run([&] { wl_data_source_send_send(state_.source, "UTF8_STRING", ends[1]); });
        close(ends[1]);
        return ends[0];
    }
    /// Answers the paste the window has asked for.
    void answer(std::string_view bytes) {
        compositor_->run([&] {
            REQUIRE(write(state_.pasteFd, bytes.data(), bytes.size()) ==
                    static_cast<ssize_t>(bytes.size()));
            close(std::exchange(state_.pasteFd, -1));
        });
    }
    /// The window has copied before, and loses the clipboard now.
    void cancel() {
        compositor_->run([&] { wl_data_source_send_cancelled(state_.source); });
    }

    struct State {
        wl_resource* source = nullptr; ///< The clipboard, if the window has copied.
        std::vector<std::string> sourceTypes;
        std::uint32_t selectionSerial = 0;
        std::string pasteType;
        int pasteFd = -1;
        std::uint32_t shape = 0;
        std::string accepted; ///< Type of the drag; empty if the window refuses it.
        std::uint32_t action = 0;
        int finished = 0; ///< Drops.
        int offers = 0;   ///< That the window has not destroyed.
    };
    [[nodiscard]] State state() const {
        State copy;
        compositor_->run([&] { copy = state_; });
        return copy;
    }

private:
    static Desktop& owner(wl_resource* resource) {
        return *static_cast<Desktop*>(wl_resource_get_user_data(resource));
    }
    static wl_resource* create(wl_client* client, const wl_interface* type, std::uint32_t version,
                               std::uint32_t id, const void* implementation, Desktop& desktop) {
        wl_resource* made = wl_resource_create(client, type, static_cast<int>(version), id);
        REQUIRE(made != nullptr);
        wl_resource_set_implementation(made, implementation, &desktop, nullptr);
        return made;
    }
    static void bindData(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
        create(client, &wl_data_device_manager_interface, version, id, &dataInterface(),
               *static_cast<Desktop*>(data));
    }
    static void bindShapes(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
        create(client, &wp_cursor_shape_manager_v1_interface, version, id, &shapeInterface(),
               *static_cast<Desktop*>(data));
    }
    static const struct wl_data_device_manager_interface& dataInterface() {
        static const struct wl_data_source_interface kSource{
            .offer =
                [](wl_client*, wl_resource* resource, const char* type) {
                    owner(resource).state_.sourceTypes.emplace_back(type);
                },
            .destroy = destroy,
            .set_actions = nullptr,
        };
        static const struct wl_data_device_interface kDevice{
            .start_drag = nullptr,
            .set_selection =
                [](wl_client*, wl_resource* resource, wl_resource* source, std::uint32_t serial) {
                    owner(resource).state_.source = source;
                    owner(resource).state_.selectionSerial = serial;
                },
            .release = destroy,
        };
        static const struct wl_data_device_manager_interface kManager{
            .create_data_source =
                [](wl_client* client, wl_resource* parent, std::uint32_t id) {
                    owner(parent).state_.sourceTypes.clear();
                    create(client, &wl_data_source_interface, 3, id, &kSource, owner(parent));
                },
            .get_data_device =
                [](wl_client* client, wl_resource* parent, std::uint32_t id, wl_resource*) {
                    owner(parent).device_ =
                        create(client, &wl_data_device_interface, 3, id, &kDevice, owner(parent));
                },
        };
        return kManager;
    }
    static const struct wl_data_offer_interface& offerInterface() {
        static const struct wl_data_offer_interface kOffer{
            .accept =
                [](wl_client*, wl_resource* resource, std::uint32_t serial, const char* type) {
                    CHECK(serial == 11);
                    owner(resource).state_.accepted = type != nullptr ? type : "";
                },
            .receive =
                [](wl_client*, wl_resource* resource, const char* type, std::int32_t fd) {
                    State& desktop = owner(resource).state_;
                    if (desktop.pasteFd >= 0) {
                        close(desktop.pasteFd);
                    }
                    desktop.pasteType = type;
                    desktop.pasteFd = fd;
                },
            .destroy =
                [](wl_client* client, wl_resource* resource) {
                    --owner(resource).state_.offers;
                    destroy(client, resource);
                },
            .finish = [](wl_client*, wl_resource* resource) { ++owner(resource).state_.finished; },
            .set_actions = [](wl_client*, wl_resource* resource, std::uint32_t,
                              std::uint32_t action) { owner(resource).state_.action = action; },
        };
        return kOffer;
    }
    static const struct wp_cursor_shape_manager_v1_interface& shapeInterface() {
        static const struct wp_cursor_shape_device_v1_interface kDevice{
            .destroy = destroy,
            .set_shape = [](wl_client*, wl_resource* resource, std::uint32_t,
                            std::uint32_t shape) { owner(resource).state_.shape = shape; },
        };
        static const struct wp_cursor_shape_manager_v1_interface kManager{
            .destroy = destroy,
            .get_pointer =
                [](wl_client* client, wl_resource* parent, std::uint32_t id, wl_resource*) {
                    create(client, &wp_cursor_shape_device_v1_interface, 1, id, &kDevice,
                           owner(parent));
                },
            .get_tablet_tool_v2 = nullptr,
        };
        return kManager;
    }

    Compositor* compositor_;
    wl_resource* device_ = nullptr;
    State state_; ///< Of the server's thread.
};

struct Fixture {
    Compositor compositor{1, Description::Parametric, true};
    Desktop desktop{compositor};
    std::unique_ptr<WaylandWindow> window = open();

    static std::unique_ptr<WaylandWindow> open() {
        auto created = WaylandWindow::create({});
        REQUIRE(created.has_value());
        return std::move(*created);
    }
    /// Delivers what either side has sent.
    std::vector<WindowEvent> events() const {
        REQUIRE(wl_display_roundtrip(window->display()) >= 0);
        std::vector<WindowEvent> events;
        REQUIRE(window->pollEvents(events).has_value());
        return events;
    }
    /// The same, and returns the text of a paste that arrived.
    std::optional<std::string> turn() const {
        std::optional<std::string> text;
        for (WindowEvent& event : events()) {
            if (auto* paste = std::get_if<PasteEvent>(&event.payload)) {
                text = std::move(paste->utf8);
            }
        }
        return text;
    }
    std::optional<std::string> paste(std::string_view bytes) {
        window->requestPaste();
        (void)turn();
        desktop.answer(bytes);
        return turn();
    }
};

} // namespace

TEST_CASE("Wayland copies answer other clients without waiting for them") {
    Fixture f;
    f.compositor.focusKeyboard();
    f.compositor.run([&] {
        wl_keyboard_send_key(f.compositor.keyboard(), 7, 0, 46, WL_KEYBOARD_KEY_STATE_PRESSED);
    });
    (void)f.turn();

    // More than a pipe holds, so it takes several frames.
    std::string text = "中文";
    text.append(200'000, 'x');
    f.window->setClipboard(text);
    (void)f.turn();
    const auto copied = f.desktop.state();
    REQUIRE(copied.source != nullptr);
    CHECK(copied.selectionSerial == 7);
    CHECK(std::ranges::contains(copied.sourceTypes, "text/plain;charset=utf-8"));

    const int reader = f.desktop.receive();
    std::string received;
    std::array<char, 4096> buffer{};
    for (ssize_t bytes = 1; bytes > 0;) {
        pollfd descriptor{.fd = reader, .events = POLLIN, .revents = 0};
        while (poll(&descriptor, 1, 0) == 0) {
            (void)f.turn();
        }
        bytes = read(reader, buffer.data(), buffer.size());
        REQUIRE(bytes >= 0);
        received.append(buffer.data(), static_cast<std::size_t>(bytes));
    }
    close(reader);
    CHECK((received == text));

    // A reader that goes away must not end the process with SIGPIPE.
    close(f.desktop.receive());
    (void)f.turn();
    (void)f.turn();
    CHECK(f.window->configureCount() > 0);
}

TEST_CASE("Wayland pastes the window's own text at once, and another client's text once it comes") {
    Fixture f;
    f.window->setClipboard("own");
    f.window->requestPaste();
    CHECK(f.turn() == "own");

    f.desktop.cancel();
    f.desktop.offer({"image/png", "text/plain", "text/plain;charset=utf-8"});
    (void)f.turn();
    CHECK(f.paste("一\r\n二\r三\n") == "一\n二\r三\n");
    CHECK(f.desktop.state().pasteType == "text/plain;charset=utf-8");

    CHECK_FALSE(f.paste("\xE4\xB8").has_value());     // Cut short.
    CHECK_FALSE(f.paste("\xED\xA0\x80").has_value()); // A surrogate.
    CHECK_FALSE(f.paste("\xC0\x80").has_value());     // Overlong.
    CHECK(f.paste("\xF0\x9F\x98\xBA") == "\xF0\x9F\x98\xBA");

    // A second request replaces one that nobody has answered.
    f.window->requestPaste();
    (void)f.turn();
    CHECK(f.paste("second") == "second");

    f.desktop.offer({"image/png"});
    (void)f.turn();
    f.window->requestPaste();
    CHECK_FALSE(f.turn().has_value());
}

TEST_CASE("Wayland gives up a paste that its owner never sends") {
    Fixture f;
    f.desktop.offer({"UTF8_STRING"});
    (void)f.turn();
    f.window->requestPaste();
    (void)f.turn();
    const int writer = f.desktop.state().pasteFd;
    REQUIRE(writer >= 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));
    CHECK_FALSE(f.turn().has_value());
    // The window has closed its end.
    pollfd descriptor{.fd = writer, .events = POLLOUT, .revents = 0};
    REQUIRE(poll(&descriptor, 1, 0) == 1);
    CHECK((static_cast<unsigned>(descriptor.revents) & unsigned{POLLERR}) != 0);
    close(writer);
}

TEST_CASE("Wayland takes dropped files and refuses other data") {
    Fixture f;
    const auto files = [&] { // One without paths if there is none.
        FileDropEvent drop;
        for (WindowEvent& event : f.events()) {
            if (auto* payload = std::get_if<FileDropEvent>(&event.payload)) {
                drop = std::move(*payload);
            }
        }
        return drop;
    };
    f.desktop.drag({"text/plain"}, 5, 5);
    CHECK(files().paths.empty());
    (void)f.turn();
    CHECK(f.desktop.state().accepted.empty());
    CHECK(f.desktop.state().action == WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);

    f.desktop.drag({"text/plain", "text/uri-list"}, 30, 40); // In place of the last one.
    (void)f.turn();
    (void)f.turn();
    CHECK(f.desktop.state().accepted == "text/uri-list");
    CHECK(f.desktop.state().action == WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    CHECK(f.desktop.state().offers == 1);
    f.desktop.drop();
    CHECK(files().paths.empty()); // Its owner has not sent it yet.
    (void)f.turn();
    f.desktop.answer("# from a file manager\r\nfile:///a%20b/%E7%81%AF.glb\r\n"
                     "file://localhost/c\nfile://elsewhere/d\r\nhttps://example.com/e\r\n"
                     "file:///bad%2\r\nfile:///bad%00\r\n");
    const auto drop = files();
    CHECK((drop.paths == std::vector<std::filesystem::path>{"/a b/灯.glb", "/c"}));
    CHECK(drop.x == 60.0); // Pixels, at a content scale of 2.
    CHECK(drop.y == 80.0);
    (void)f.turn();
    CHECK(f.desktop.state().finished == 1);
    CHECK(f.desktop.state().offers == 0);
}

TEST_CASE("Wayland keys carry the label of the layout, and presses are counted") {
    using kagami::platform::KeyCode;
    Fixture f;
    f.compositor.focusKeyboard("de", "");
    const auto send = [&](std::uint32_t key) {
        wl_keyboard_send_key(f.compositor.keyboard(), 7, 0, key, WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_keyboard_send_key(f.compositor.keyboard(), 7, 0, key, WL_KEYBOARD_KEY_STATE_RELEASED);
    };
    f.compositor.run([&] {
        send(21); // KEY_Y, labelled Z
        send(12); // KEY_MINUS, labelled ß
        send(62); // KEY_F4
        wl_pointer_send_enter(f.compositor.pointer(), 3, f.compositor.surface(), 0, 0);
        for (const auto state : {WL_POINTER_BUTTON_STATE_PRESSED, WL_POINTER_BUTTON_STATE_RELEASED,
                                 WL_POINTER_BUTTON_STATE_PRESSED}) {
            wl_pointer_send_button(f.compositor.pointer(), 4, 0, BTN_LEFT, state);
        }
    });
    std::vector<std::pair<KeyCode, KeyCode>> keys;
    std::vector<int> clicks;
    for (const auto& event : f.events()) {
        if (const auto* key = std::get_if<kagami::platform::KeyEvent>(&event.payload);
            key != nullptr && key->pressed) {
            keys.emplace_back(key->key, key->label);
        }
        if (const auto* button = std::get_if<kagami::platform::MouseButtonEvent>(&event.payload);
            button != nullptr && button->pressed) {
            clicks.push_back(button->clicks);
        }
    }
    CHECK((keys == std::vector{std::pair{KeyCode::Y, KeyCode::Z},
                               std::pair{KeyCode::Minus, KeyCode::Minus},
                               std::pair{KeyCode::F4, KeyCode::F4}}));
    CHECK((clicks == std::vector{1, 2}));
}

TEST_CASE("Wayland shows the shape of the pointer, also after it comes back") {
    Fixture f;
    const auto enter = [&] {
        f.compositor.run([&] {
            wl_pointer_send_enter(f.compositor.pointer(), 3, f.compositor.surface(), 0, 0);
        });
        (void)f.turn();
        (void)f.turn();
    };
    enter();
    CHECK(f.desktop.state().shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
    f.window->setCursor(CursorShape::ResizeHorizontal);
    (void)f.turn();
    CHECK(f.desktop.state().shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE);

    f.compositor.run(
        [&] { wl_pointer_send_leave(f.compositor.pointer(), 4, f.compositor.surface()); });
    (void)f.turn();
    f.window->setCursor(CursorShape::Text);
    (void)f.turn();
    CHECK(f.desktop.state().shape ==
          WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE); // Not ours to set now.
    enter();
    CHECK(f.desktop.state().shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
}

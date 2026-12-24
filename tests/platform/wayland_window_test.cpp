// SPDX-License-Identifier: Apache-2.0
// Protocol-level Wayland tests against the running compositor (roadmap Phase 1). They map a
// real, briefly visible window with a test-only wl_shm buffer. Without WAYLAND_DISPLAY the
// suite exits with code 77, which ctest reports as skipped.

#include "backends.hpp"
#include "linux/wayland_window.hpp"

#include <kagami/platform/system.hpp>

// This suite provides its own main() (skip handling), so it instantiates doctest here.
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using kagami::platform::WindowDesc;
using kagami::platform::WindowEvent;
using kagami::platform::detail::WaylandWindow;

constexpr std::uint64_t kTimeoutNs = 5'000'000'000ULL;

std::string_view env(const char* name) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test setup
    const char* value = std::getenv(name);
    return value != nullptr ? std::string_view(value) : std::string_view();
}

/// Live-session runs (ctest label "live") set KAGAMI_TEST_REQUIRE_INPUT=1: a missing keyboard
/// or pointer is then a failure instead of a headless skip.
bool inputRequired() {
    return env("KAGAMI_TEST_REQUIRE_INPUT") == "1";
}

/// True when the seat has the device. Otherwise a failure in live runs, a logged skip headless.
bool seatProvides(bool present, const char* device) {
    if (!present) {
        const std::string what = std::string("seat has no ") + device;
        if (inputRequired()) {
            FAIL_CHECK(what);
        } else {
            const std::string skipped = "skipped (headless): " + what;
            MESSAGE(skipped);
        }
    }
    return present;
}

std::unique_ptr<WaylandWindow> makeWindow() {
    auto window = WaylandWindow::create(WindowDesc{.title = "kagami platform test",
                                                   .appId = "dev.kagami.platform-test",
                                                   .width = 320,
                                                   .height = 200});
    if (!window) {
        FAIL(window.error().message);
    }
    return std::move(*window);
}

/// Test-only shared-memory buffer, so a window can be mapped without a Vulkan swapchain.
class ShmBuffer {
public:
    ShmBuffer(wl_display* display, std::uint32_t width, std::uint32_t height) {
        static constexpr wl_registry_listener kListener{
            .global =
                [](void* data, wl_registry* registry, std::uint32_t name, const char* interface,
                   std::uint32_t) {
                    if (std::string_view(interface) == wl_shm_interface.name) {
                        *static_cast<wl_shm**>(data) = static_cast<wl_shm*>(
                            wl_registry_bind(registry, name, &wl_shm_interface, 1));
                    }
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) {},
        };
        wl_registry* registry = wl_display_get_registry(display);
        wl_registry_add_listener(registry, &kListener, static_cast<void*>(&shm_));
        wl_display_roundtrip(display);
        wl_registry_destroy(registry);
        REQUIRE(shm_ != nullptr);

        const std::uint32_t stride = width * 4;
        const std::size_t size = std::size_t{stride} * height;
        const int fd = memfd_create("kagami-test-buffer", MFD_CLOEXEC);
        REQUIRE(fd >= 0);
        REQUIRE(ftruncate(fd, static_cast<off_t>(size)) == 0);
        void* pixels = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        REQUIRE(pixels != MAP_FAILED);
        std::memset(pixels, 0x40, size); // dark grey
        munmap(pixels, size);
        wl_shm_pool* pool = wl_shm_create_pool(shm_, fd, static_cast<std::int32_t>(size));
        buffer_ = wl_shm_pool_create_buffer(
            pool, 0, static_cast<std::int32_t>(width), static_cast<std::int32_t>(height),
            static_cast<std::int32_t>(stride), WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        close(fd);
    }
    ShmBuffer(const ShmBuffer&) = delete;
    ShmBuffer& operator=(const ShmBuffer&) = delete;
    ShmBuffer(ShmBuffer&&) = delete;
    ShmBuffer& operator=(ShmBuffer&&) = delete;
    ~ShmBuffer() {
        wl_buffer_destroy(buffer_);
        wl_shm_destroy(shm_);
    }

    [[nodiscard]] wl_buffer* buffer() const noexcept { return buffer_; }

private:
    wl_shm* shm_ = nullptr;
    wl_buffer* buffer_ = nullptr;
};

/// Attaches `buffer`, commits and waits until the compositor reports the frame as presented.
bool presentAndWait(WaylandWindow& window, wl_buffer* buffer) {
    bool done = false;
    static constexpr wl_callback_listener kFrameListener{
        .done =
            [](void* data, wl_callback* callback, std::uint32_t) {
                *static_cast<bool*>(data) = true;
                wl_callback_destroy(callback);
            },
    };
    wl_surface* surface = window.surface();
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, INT32_MAX, INT32_MAX);
    wl_callback* frame = wl_surface_frame(surface);
    wl_callback_add_listener(frame, &kFrameListener, &done);
    wl_surface_commit(surface);

    std::vector<WindowEvent> events;
    const std::uint64_t deadline = kagami::platform::monotonicNanoseconds() + kTimeoutNs;
    bool polled = true;
    while (!done && polled && kagami::platform::monotonicNanoseconds() < deadline) {
        polled = window.pollEvents(events).has_value();
        wl_display_roundtrip(window.display());
    }
    if (!done) {
        // The listener points at this stack frame: never leave the callback alive past it.
        wl_callback_destroy(frame);
    }
    CHECK(polled);
    return done;
}

} // namespace

TEST_CASE("Wayland window configures, maps and presents an shm frame") {
    MESSAGE("compositor session: XDG_CURRENT_DESKTOP=", env("XDG_CURRENT_DESKTOP"),
            " WAYLAND_DISPLAY=", env("WAYLAND_DISPLAY"));
    auto window = makeWindow();
    CHECK(window->configureCount() >= 1);
    const auto logical = window->logicalExtent();
    CHECK(logical.width > 0);
    CHECK(logical.height > 0);
    const auto extent = window->framebufferExtent();
    CHECK((extent == kagami::platform::detail::scaledExtent(logical.width, logical.height,
                                                            window->contentScale())));
    CHECK((window->serverSideDecorations() || window->usesLibdecor()));
    MESSAGE("scale=", window->contentScale(), " fractional=", window->usesFractionalScale(),
            " server-side decorations=", window->serverSideDecorations(),
            " input-timestamps=", window->hasInputTimestamps());

    const auto native = window->nativeHandle();
    CHECK((native.backend == kagami::platform::WindowBackend::Wayland));
    CHECK(native.display == window->display());
    CHECK(native.surface == window->surface());

    std::vector<WindowEvent> events;
    REQUIRE(window->pollEvents(events).has_value());
    const bool sawInitialResize = std::ranges::any_of(events, [](const WindowEvent& event) {
        return std::holds_alternative<kagami::platform::ResizeEvent>(event.payload);
    });
    CHECK(sawInitialResize);

    const ShmBuffer buffer(window->display(), extent.width, extent.height);
    CHECK(presentAndWait(*window, buffer.buffer()));
}

TEST_CASE("Wayland window goes fullscreen and returns to its windowed size") {
    auto window = makeWindow();
    const auto present = [&] {
        const auto extent = window->framebufferExtent();
        const ShmBuffer buffer(window->display(), extent.width, extent.height);
        return presentAndWait(*window, buffer.buffer());
    };
    REQUIRE(present());
    CHECK_FALSE(window->fullscreen());
    const auto windowed = window->logicalExtent();
    // The state and the size may come with two configures, so wait for both.
    const auto reaches = [&](bool fullscreen) {
        const auto reached = [&] {
            return window->fullscreen() == fullscreen &&
                   (window->logicalExtent() == windowed) != fullscreen;
        };
        window->setFullscreen(fullscreen);
        const std::uint64_t deadline = kagami::platform::monotonicNanoseconds() + kTimeoutNs;
        std::vector<WindowEvent> events;
        while (!reached() && kagami::platform::monotonicNanoseconds() < deadline) {
            REQUIRE(window->pollEvents(events).has_value());
            wl_display_roundtrip(window->display());
        }
        return reached();
    };

    REQUIRE(reaches(true));
    const auto full = window->logicalExtent();
    MESSAGE("windowed ", windowed.width, "x", windowed.height, ", fullscreen ", full.width, "x",
            full.height);
    CHECK(full.width > windowed.width);
    CHECK(full.height > windowed.height);
    CHECK(present());

    REQUIRE(reaches(false));
    CHECK(present());
}

TEST_CASE("Wayland keyboard: keymap and timestamped physical keys") {
    auto window = makeWindow();
    if (!seatProvides(window->hasKeyboard(), "keyboard")) {
        return;
    }
    CHECK(window->hasKeymap());

    std::vector<WindowEvent> events;
    REQUIRE(window->pollEvents(events).has_value());
    events.clear();
    const std::uint64_t before = kagami::platform::monotonicNanoseconds();
    window->injectKeyForTest(30, true); // KEY_A
    window->injectKeyForTest(30, false);
    REQUIRE(window->pollEvents(events).has_value());
    const std::uint64_t after = kagami::platform::monotonicNanoseconds();

    std::vector<kagami::platform::KeyEvent> keys;
    std::size_t textEvents = 0;
    for (const WindowEvent& event : events) {
        CHECK(event.timestampNs >= before);
        CHECK(event.timestampNs <= after);
        if (const auto* key = std::get_if<kagami::platform::KeyEvent>(&event.payload)) {
            keys.push_back(*key);
        } else if (const auto* text = std::get_if<kagami::platform::TextEvent>(&event.payload)) {
            CHECK(text->utf8[0] != '\0');
            ++textEvents;
        }
    }
    REQUIRE(keys.size() == 2);
    CHECK((keys[0].key == kagami::platform::KeyCode::A));
    CHECK(keys[0].pressed);
    CHECK_FALSE(keys[1].pressed);
    CHECK(textEvents <= 1); // the layout decides the character; only the press produces text
}

TEST_CASE("Wayland pointer lock requests the constraint and releases it") {
    auto window = makeWindow();
    if (!seatProvides(window->hasPointer(), "pointer")) {
        return;
    }
    const auto locked = window->setPointerLocked(true);
    if (!locked) {
        FAIL(locked.error().message);
    }
    CHECK(window->pointerLockRequested());
    std::vector<WindowEvent> events;
    REQUIRE(window->pollEvents(events).has_value());
    wl_display_roundtrip(window->display());
    REQUIRE(window->pollEvents(events).has_value());
    // Activation depends on pointer focus, which an unattended test cannot guarantee.
    MESSAGE("lock active after request: ", window->pointerLocked());
    REQUIRE(window->setPointerLocked(false).has_value());
    CHECK_FALSE(window->pointerLockRequested());
    CHECK_FALSE(window->pointerLocked());
    CHECK(wl_display_get_error(window->display()) == 0);
}

// Under sanitizers the test launcher points libdecor at an empty plugin directory
// (KAGAMI_LIBDECOR_FALLBACK), so this exercises the engine's libdecor integration through
// libdecor's built-in fallback plugin instead of the uninstrumented GTK/Cairo plugins.
TEST_CASE("Wayland libdecor fallback configures a window") {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
    REQUIRE(setenv("KAGAMI_WAYLAND_FORCE_LIBDECOR", "1", 1) == 0);
    auto window = WaylandWindow::create(WindowDesc{.title = "kagami libdecor test",
                                                   .appId = "dev.kagami.platform-test",
                                                   .width = 320,
                                                   .height = 200});
    // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
    unsetenv("KAGAMI_WAYLAND_FORCE_LIBDECOR");
    if (!window) {
        FAIL(window.error().message);
    }
    CHECK((*window)->usesLibdecor());
    CHECK((*window)->configureCount() >= 1);
    const auto extent = (*window)->framebufferExtent();
    const ShmBuffer buffer((*window)->display(), extent.width, extent.height);
    CHECK(presentAndWait(**window, buffer.buffer()));
}

int main(int argc, const char* const* argv) {
    if (env("WAYLAND_DISPLAY").empty()) {
        // NOLINTNEXTLINE(cert-err33-c): best-effort diagnostic before exiting
        std::fputs("WAYLAND_DISPLAY is not set; skipping Wayland tests\n", stderr);
        return 77;
    }
    doctest::Context context(argc, argv);
    return context.run();
}

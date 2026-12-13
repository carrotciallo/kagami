// SPDX-License-Identifier: Apache-2.0
#include "backends.hpp"

#include <kagami/platform/file_watcher.hpp>
#include <kagami/platform/input.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/platform/window.hpp>

#include <doctest/doctest.h>

#ifdef __linux__
#include <unistd.h>
#endif

#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <string>
#include <thread>

using kagami::platform::KeyCode;

TEST_CASE("evdev codes map to physical keys") {
    using kagami::platform::keyCodeFromEvdev;
    CHECK((keyCodeFromEvdev(30) == KeyCode::A));      // KEY_A
    CHECK((keyCodeFromEvdev(17) == KeyCode::W));      // KEY_W
    CHECK((keyCodeFromEvdev(1) == KeyCode::Escape));  // KEY_ESC
    CHECK((keyCodeFromEvdev(11) == KeyCode::Digit0)); // KEY_0
    CHECK((keyCodeFromEvdev(88) == KeyCode::F12));    // KEY_F12
    CHECK((keyCodeFromEvdev(103) == KeyCode::Up));    // KEY_UP
    CHECK((keyCodeFromEvdev(126) == KeyCode::RightSuper));
    CHECK((keyCodeFromEvdev(0) == KeyCode::Unknown));
    CHECK((keyCodeFromEvdev(100000) == KeyCode::Unknown));
}

TEST_CASE("set-1 scancodes map to the same physical keys") {
    using kagami::platform::keyCodeFromSet1Scancode;
    CHECK((keyCodeFromSet1Scancode(0x1E) == KeyCode::A));
    CHECK((keyCodeFromSet1Scancode(0x1D) == KeyCode::LeftControl));
    CHECK((keyCodeFromSet1Scancode(0xE01D) == KeyCode::RightControl));
    CHECK((keyCodeFromSet1Scancode(0xE048) == KeyCode::Up));
    CHECK((keyCodeFromSet1Scancode(0x48) == KeyCode::Unknown)); // keypad 8, not mapped
    CHECK((keyCodeFromSet1Scancode(0xE05B) == KeyCode::LeftSuper));
}

TEST_CASE("fractional scaling rounds half away from zero") {
    using kagami::platform::detail::scaledExtent;
    CHECK((scaledExtent(1280, 720, 1.0) == kagami::platform::Extent{1280, 720}));
    CHECK((scaledExtent(1280, 720, 1.25) == kagami::platform::Extent{1600, 900}));
    CHECK(
        (scaledExtent(101, 3, 1.5) == kagami::platform::Extent{152, 5})); // 151.5 -> 152, 4.5 -> 5
}

TEST_CASE("implausible OS timestamps fall back to the receipt time") {
    using kagami::platform::detail::plausibleTimestamp;
    constexpr std::uint64_t kNow = 50'000'000'000ULL;
    CHECK(plausibleTimestamp(kNow - 2'000'000, kNow) == kNow - 2'000'000);
    CHECK(plausibleTimestamp(kNow + 900'000'000, kNow) == kNow + 900'000'000);
    CHECK(plausibleTimestamp(1'000, kNow) == kNow);
}

TEST_CASE("monotonic clock never goes backwards") {
    std::uint64_t previous = kagami::platform::monotonicNanoseconds();
    for (int i = 0; i < 10'000; ++i) {
        const std::uint64_t now = kagami::platform::monotonicNanoseconds();
        REQUIRE(now >= previous);
        previous = now;
    }
}

TEST_CASE("atomic file write round-trips") {
    const auto directory = std::filesystem::temp_directory_path() / "kagami-platform-test";
    std::filesystem::create_directories(directory);
    const auto path = directory / "roundtrip.bin";
    const std::array<std::byte, 5> data{std::byte{0}, std::byte{1}, std::byte{0xFE},
                                        std::byte{0x7F}, std::byte{42}};
    REQUIRE(kagami::platform::writeFileAtomic(path, data).has_value());
    const auto read = kagami::platform::readFile(path);
    REQUIRE(read.has_value());
    CHECK(read->size() == data.size());
    CHECK(std::equal(data.begin(), data.end(), read->begin()));
    // The uniquely named temporary is renamed away: only the target remains.
    CHECK(std::distance(std::filesystem::directory_iterator(directory),
                        std::filesystem::directory_iterator()) == 1);

    const auto missing = kagami::platform::readFile(directory / "missing.bin");
    REQUIRE_FALSE(missing.has_value());
    CHECK((missing.error().code == kagami::ErrorCode::NotFound));
    const auto notAFile = kagami::platform::readFile(directory);
    REQUIRE_FALSE(notAFile.has_value());
    CHECK((notAFile.error().code == kagami::ErrorCode::InvalidArgument));
    std::filesystem::remove_all(directory);
}

namespace {

/// Polls until the watcher reports a change (bounded: notification may be asynchronous).
[[nodiscard]] bool changeArrives(kagami::platform::FileWatcher& watcher) {
    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (watcher.poll()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return false;
}

} // namespace

TEST_CASE("file watcher reports changes below its root") {
    const auto root = std::filesystem::temp_directory_path() / "kagami-watch-test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "existing");
    {
        auto watcher = kagami::platform::FileWatcher::create(root);
        REQUIRE(watcher.has_value());
        CHECK_FALSE(watcher->poll());

        const std::array<std::byte, 1> data{std::byte{1}};
        REQUIRE(kagami::platform::writeFileAtomic(root / "existing" / "a.txt", data).has_value());
        CHECK(changeArrives(*watcher));
        // A directory created after the watch started is watched too.
        std::filesystem::create_directories(root / "fresh");
        CHECK(changeArrives(*watcher));
        REQUIRE(kagami::platform::writeFileAtomic(root / "fresh" / "b.txt", data).has_value());
        CHECK(changeArrives(*watcher));

        CHECK_FALSE(kagami::platform::FileWatcher::create(root / "missing").has_value());
    }
    std::filesystem::remove_all(root);
}

#ifdef __linux__
TEST_CASE("file watcher reports directories it cannot watch") {
    if (geteuid() == 0) {
        return; // Root reads any directory: the fault cannot be injected.
    }
    const auto root = std::filesystem::temp_directory_path() / "kagami-watch-denied-test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "locked");
    const auto lock = [&](bool locked) {
        std::filesystem::permissions(root / "locked", locked ? std::filesystem::perms::none
                                                             : std::filesystem::perms::owner_all);
    };
    lock(true);
    CHECK_FALSE(kagami::platform::FileWatcher::create(root).has_value());
    lock(false);
    {
        auto watcher = kagami::platform::FileWatcher::create(root);
        REQUIRE(watcher.has_value());
        // A new directory that cannot be watched keeps poll() reporting until it can be.
        std::filesystem::create_directories(root / "later");
        std::filesystem::permissions(root / "later", std::filesystem::perms::none);
        CHECK(changeArrives(*watcher));
        CHECK(watcher->poll());
        CHECK(watcher->poll());
        std::filesystem::permissions(root / "later", std::filesystem::perms::owner_all);
        CHECK(watcher->poll()); // Retries and now watches it.
        CHECK_FALSE(watcher->poll());
        const std::array<std::byte, 1> data{std::byte{1}};
        REQUIRE(kagami::platform::writeFileAtomic(root / "later" / "c.txt", data).has_value());
        CHECK(changeArrives(*watcher));
    }
    std::filesystem::remove_all(root);
}
#endif

TEST_CASE("backend names") {
    CHECK(kagami::platform::toString(kagami::platform::WindowBackend::Wayland) == "wayland");
    CHECK(kagami::platform::toString(kagami::platform::WindowBackend::Win32) == "win32");
}

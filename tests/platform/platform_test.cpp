// SPDX-License-Identifier: Apache-2.0
#include "backends.hpp"
#include "scratch_dir.hpp"

#include <kagami/platform/directories.hpp>
#include <kagami/platform/file_watcher.hpp>
#include <kagami/platform/input.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/platform/window.hpp>

#include <doctest/doctest.h>

#ifdef __linux__
#include <unistd.h>

#include <cstdlib>
#endif

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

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

TEST_CASE("labels name the key that types them on a US keyboard") {
    using kagami::platform::keyCodeFromLabel;
    CHECK((keyCodeFromLabel(U'a') == KeyCode::A));
    CHECK((keyCodeFromLabel(U'Z') == KeyCode::Z));
    CHECK((keyCodeFromLabel(U'9') == KeyCode::Digit9));
    CHECK((keyCodeFromLabel(U'/') == KeyCode::Slash));
    CHECK((keyCodeFromLabel(U'я') == KeyCode::Unknown));
    CHECK((keyCodeFromLabel(0) == KeyCode::Unknown));
}

TEST_CASE("clicks count while they come close in time and place") {
    using kagami::platform::MouseButton;
    kagami::platform::detail::ClickCounter counter;
    constexpr std::uint64_t kMs = 1'000'000;
    const auto left = [&](std::uint64_t ms, double x) {
        return int{counter.press(MouseButton::Left, ms * kMs, x, 0, {})};
    };
    CHECK(left(0, 0) == 1); // Also at the first moment of the clock.
    CHECK(left(300, 4) == 2);
    CHECK(left(700, 0) == 3);
    CHECK(left(1101, 0) == 1); // Too late.
    CHECK(left(1200, 5) == 1); // Too far.
    CHECK(left(1100, 5) == 1); // Back in time.
    CHECK(int{counter.press(MouseButton::Right, 1150 * kMs, 5, 0, {})} == 1);
    for (std::uint64_t i = 0; i < 300; ++i) {
        (void)left(2000 + i, 0);
    }
    CHECK(left(2300, 0) == 255);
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
    const kagami::test::ScratchDir scratch("platform-test");
    const std::filesystem::path& directory = scratch.path();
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
}

TEST_CASE("a durable write replaces the file and leaves nothing behind") {
    const kagami::test::ScratchDir scratch("durable-test");
    const auto path = scratch.path() / "save.json";
    for (const std::byte content : {std::byte{1}, std::byte{2}}) {
        const std::array data{content};
        REQUIRE(kagami::platform::writeFileAtomic(path, data, kagami::platform::Durability::Disk)
                    .has_value());
        const auto read = kagami::platform::readFile(path);
        REQUIRE(read.has_value());
        CHECK((*read == std::vector(data.begin(), data.end())));
    }
    CHECK(std::distance(std::filesystem::directory_iterator(scratch.path()),
                        std::filesystem::directory_iterator()) == 1);
    CHECK_FALSE(kagami::platform::writeFileAtomic(scratch.path() / "missing" / "a", {},
                                                  kagami::platform::Durability::Disk)
                    .has_value());
}

TEST_CASE("the directory of the program contains the program") {
    const auto directory = kagami::platform::executableDirectory();
    REQUIRE(directory.has_value());
    CHECK(directory->is_absolute());
#ifdef _WIN32
    CHECK(std::filesystem::exists(*directory / "kagami_platform_tests.exe"));
#else
    CHECK(std::filesystem::exists(*directory / "kagami_platform_tests"));
#endif
}

TEST_CASE("user directories below a root are created, and an id is a plain name") {
    using kagami::platform::userDirectories;
    const kagami::test::ScratchDir scratch("user-dirs-test");
    const auto root = scratch.path() / "user";
    const auto directories = userDirectories("dev.kagami.test", root);
    REQUIRE(directories.has_value());
    CHECK((directories->config == root / "config"));
    CHECK(std::filesystem::is_directory(directories->config));
    CHECK(std::filesystem::is_directory(directories->data));
    CHECK(std::filesystem::is_directory(directories->cache));
    for (const char* id : {"", "..", ".hidden", "a/b", "a\\b", "c:", "dots.", "sp ace"}) {
        CAPTURE(id);
        CHECK_FALSE(userDirectories(id, root).has_value());
    }
    // A file where a directory belongs.
    REQUIRE(kagami::platform::writeFileAtomic(scratch.path() / "file", {}).has_value());
    CHECK_FALSE(userDirectories("dev.kagami.test", scratch.path() / "file").has_value());
}

#ifdef __linux__
namespace {

// NOLINTBEGIN(concurrency-mt-unsafe): the test program has one thread
/// Sets an environment variable for one scope.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const std::string& value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            old_ = old;
        }
        ::setenv(name, value.c_str(), 1);
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
    ScopedEnv(ScopedEnv&&) = delete;
    ScopedEnv& operator=(ScopedEnv&&) = delete;
    ~ScopedEnv() {
        if (old_) {
            ::setenv(name_, old_->c_str(), 1);
        } else {
            ::unsetenv(name_);
        }
    }

private:
    const char* name_;
    std::optional<std::string> old_;
};
// NOLINTEND(concurrency-mt-unsafe)

} // namespace

TEST_CASE("user directories follow the XDG variables, and ignore relative ones") {
    using kagami::platform::userDirectories;
    const kagami::test::ScratchDir scratch("xdg-test");
    const ScopedEnv home("HOME", (scratch.path() / "home").string());
    const ScopedEnv config("XDG_CONFIG_HOME", (scratch.path() / "config").string());
    const ScopedEnv data("XDG_DATA_HOME", "relative/data");
    const ScopedEnv cache("XDG_CACHE_HOME", "");
    const auto directories = userDirectories("dev.kagami.test");
    REQUIRE(directories.has_value());
    CHECK((directories->config == scratch.path() / "config/dev.kagami.test"));
    CHECK((directories->data == scratch.path() / "home/.local/share/dev.kagami.test"));
    CHECK((directories->cache == scratch.path() / "home/.cache/dev.kagami.test"));
    CHECK(std::filesystem::is_directory(directories->data));

    const ScopedEnv homeless("HOME", "");
    CHECK_FALSE(userDirectories("dev.kagami.test").has_value());
}

TEST_CASE("the locale of the user is a BCP 47 name") {
    using kagami::platform::userLocale;
    const ScopedEnv all("LC_ALL", "");
    const ScopedEnv messages("LC_MESSAGES", "");
    const ScopedEnv language("LANG", "zh_CN.UTF-8");
    CHECK(userLocale() == "zh-CN");
    const ScopedEnv plain("LC_MESSAGES", "de@euro");
    CHECK(userLocale() == "de");
    const ScopedEnv none("LC_ALL", "C.UTF-8");
    CHECK(userLocale().empty());
}
#endif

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
    const kagami::test::ScratchDir scratch("watch-test");
    const std::filesystem::path& root = scratch.path();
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
}

#ifdef __linux__
TEST_CASE("file watcher reports directories it cannot watch") {
    if (geteuid() == 0) {
        return; // Root reads any directory: the fault cannot be injected.
    }
    const kagami::test::ScratchDir scratch("watch-denied-test");
    const std::filesystem::path& root = scratch.path();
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
}
#endif

TEST_CASE("backend names") {
    CHECK(kagami::platform::toString(kagami::platform::WindowBackend::Wayland) == "wayland");
    CHECK(kagami::platform::toString(kagami::platform::WindowBackend::Win32) == "win32");
}

// SPDX-License-Identifier: Apache-2.0
// The diorama as a player gets it (docs/shipping.md §6): its data lies next to the program, and
// its log in the cache directory of the user.
//
//   kagami-diorama [--windowed] [--user-dir DIR] [--selftest [INPUT.json]]
#include "game.hpp"
#include "play.hpp"
#include "self_test.hpp"

#include <kagami/core/log.hpp>
#include <kagami/core/log_file.hpp>
#include <kagami/platform/directories.hpp>
#include <kagami/platform/system.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace {

using namespace kagami; // NOLINT(google-build-using-namespace): application entry point.

struct Options {
    std::string userDirectory;
    bool windowed = false;
    bool selfTest = false;
    std::string input;
};

[[nodiscard]] std::optional<Options> parseOptions(std::span<const char* const> args) {
    Options options;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view name = args[i];
        if (name == "--user-dir" && i + 1 < args.size()) {
            options.userDirectory = args[++i];
        } else if (name == "--windowed") {
            options.windowed = true;
        } else if (name == "--selftest") {
            options.selfTest = true;
            if (i + 1 < args.size() && !std::string_view(args[i + 1]).starts_with("--")) {
                options.input = args[++i];
            }
        } else {
            return std::nullopt;
        }
    }
    return options;
}

/// The directories of the user, with the log open. A game that cannot write there still runs.
[[nodiscard]] std::optional<platform::UserDirectories> openUser(const Options& options) {
    auto user = platform::userDirectories(diorama::kApplicationId, options.userDirectory);
    if (!user) {
        logWarn("nothing will be kept: {}", user.error().message);
        return std::nullopt;
    }
    if (auto log = logToFile(user->cache / "log.txt"); !log) {
        logWarn("{}", log.error().message);
    }
    return std::move(*user);
}

[[nodiscard]] Result<void> run(const Options& options) {
    const auto program = platform::executableDirectory();
    if (!program) {
        return std::unexpected(program.error());
    }
    const std::filesystem::path data = *program / "data";
    diorama::Setup setup{.assets = data / "assets",
                         .shaders = (data / "shaders").string(),
                         .hrtf = data / "audio" / "fabian.khrtf",
                         .user = openUser(options),
                         .input = options.input,
                         .window = !options.selfTest,
                         .windowed = options.windowed};
    if (setup.window && setup.user) {
        setup.settings = runtime::loadSettings(diorama::settingsFile(*setup.user));
    }
    return diorama::open(setup).and_then([&](const std::unique_ptr<diorama::Game>& game) {
        return (options.selfTest ? diorama::selfTest(*game, setup) : diorama::play(*game))
            .transform([&] { diorama::savePipelines(*game); });
    });
}

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): only std::bad_alloc can escape, which terminates.
int main(int argc, char** argv) {
    platform::attachParentConsole();
    const auto options =
        parseOptions(std::span<const char* const>(argv, static_cast<std::size_t>(argc)));
    if (!options) {
        logError("usage: [--windowed] [--user-dir DIR] [--selftest [INPUT.json]]");
        return 2;
    }
    if (const auto result = run(*options); !result) {
        logError("{}", result.error().message);
        return 1;
    }
    return 0;
}

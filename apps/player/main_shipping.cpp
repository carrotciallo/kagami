// SPDX-License-Identifier: Apache-2.0
// Standalone generic game player for shipping packages (RFC 0006 §3.6, docs/shipping.md §6):
// loads data/game.json and data/ next to the executable, and writes logs to the user cache.
//
//   kagami_player [--windowed] [--user-dir DIR] [--locale CODE] [--input FILE]
#include "package.hpp"
#include "runner.hpp"

#include <kagami/core/log.hpp>
#include <kagami/core/log_file.hpp>
#include <kagami/platform/directories.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace kagami; // NOLINT(google-build-using-namespace): application entry point.

struct Options {
    std::string userDirectory;
    std::string locale;
    std::string input;
    bool windowed = false;
};

[[nodiscard]] std::optional<Options> parseOptions(std::span<const char* const> args) {
    Options options;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view name = args[i];
        if (name == "--windowed") {
            options.windowed = true;
        } else if (name == "--user-dir" && i + 1 < args.size()) {
            options.userDirectory = args[++i];
        } else if (name == "--locale" && i + 1 < args.size()) {
            options.locale = args[++i];
        } else if (name == "--input" && i + 1 < args.size()) {
            options.input = args[++i];
        } else {
            return std::nullopt;
        }
    }
    return options;
}

[[nodiscard]] std::string textOf(std::span<const std::byte> bytes) {
    std::string text(bytes.size(), '\0');
    std::ranges::transform(bytes, text.begin(),
                           [](std::byte byte) { return std::to_integer<char>(byte); });
    return text;
}

[[nodiscard]] std::optional<platform::UserDirectories> openUser(std::string_view applicationId,
                                                                const Options& options) {
    auto user = platform::userDirectories(applicationId, options.userDirectory);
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
    auto game =
        platform::readFile(data / "game.json").and_then([](const std::vector<std::byte>& bytes) {
            return exporter::parseGame(textOf(bytes));
        });
    if (!game) {
        return std::unexpected(game.error());
    }
    auto user = openUser(game->id, options);
    runtime::Settings settings;
    if (user) {
        settings = runtime::loadSettings(player::settingsFile(*user));
    }
    if (!options.locale.empty()) {
        settings.locale = options.locale;
    }
    return player::runWindowed({.game = std::move(*game),
                                .assets = data / "assets",
                                .shaders = (data / "shaders").string(),
                                .hrtf = data / "audio" / "fabian.khrtf",
                                .user = std::move(user),
                                .input = options.input,
                                .windowed = options.windowed,
                                .validation = rhi::ValidationMode::Off,
                                .settings = std::move(settings)});
}

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): only std::bad_alloc can escape, which terminates.
int main(int argc, char** argv) {
    platform::attachParentConsole();
    const auto options =
        parseOptions(std::span<const char* const>(argv, static_cast<std::size_t>(argc)));
    if (!options) {
        logError("usage: [--windowed] [--user-dir DIR] [--locale CODE] [--input FILE]");
        return 2;
    }
    if (const auto result = run(*options); !result) {
        logError("{}", result.error().message);
        return 1;
    }
    return 0;
}

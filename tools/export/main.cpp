// SPDX-License-Identifier: Apache-2.0
// kagami_export: writes the package of a game (docs/shipping.md §7).
//
//   kagami_export --game FILE.game.json --platform linux|windows --program FILE --assets DIR
//                 --shaders DIR --hrtf FILE --license FILE --notices FILE
//                 --asset-licenses FILE --out DIR [--vendor DIR]
#include "json_members.hpp"
#include "package.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace {

using namespace kagami; // NOLINT(google-build-using-namespace): application entry point.

constexpr std::string_view kUsage =
    "usage: kagami_export --game FILE.game.json --platform linux|windows --program FILE "
    "--assets DIR --shaders DIR --hrtf FILE --license FILE --notices FILE "
    "--asset-licenses FILE --out DIR [--vendor DIR]";

[[nodiscard]] std::optional<exporter::Platform> parsePlatform(std::string_view text) {
    if (text == "linux") {
        return exporter::Platform::Linux;
    }
    return text == "windows" ? std::optional(exporter::Platform::Windows) : std::nullopt;
}

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): only std::bad_alloc can escape, which terminates.
int main(int argc, char** argv) {
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    std::map<std::string_view, std::string> options{
        {"--game", ""},           {"--platform", ""}, {"--program", ""}, {"--assets", ""},
        {"--shaders", ""},        {"--hrtf", ""},     {"--license", ""}, {"--notices", ""},
        {"--asset-licenses", ""}, {"--out", ""},      {"--vendor", ""}};
    if (args.size() % 2 == 0) {
        logError("{}", kUsage);
        return 2;
    }
    for (std::size_t i = 1; i + 1 < args.size(); i += 2) {
        const auto option = options.find(args[i]);
        if (option == options.end()) {
            logError("{}", kUsage);
            return 2;
        }
        option->second = args[i + 1];
    }
    const auto platform = parsePlatform(options["--platform"]);
    for (const auto& [name, value] : options) {
        if ((value.empty() && name != "--vendor") || !platform) {
            logError("{}", kUsage);
            return 2;
        }
    }
    const auto written =
        platform::readFile(options["--game"])
            .and_then([](const auto& bytes) { return exporter::parseGame(cooker::asText(bytes)); })
            .and_then([&](exporter::GameDescription&& game) {
                return exporter::writePackage({.game = std::move(game),
                                               .platform = *platform,
                                               .program = options["--program"],
                                               .assets = options["--assets"],
                                               .shaders = options["--shaders"],
                                               .hrtf = options["--hrtf"],
                                               .license = options["--license"],
                                               .notices = options["--notices"],
                                               .assetLicenses = {options["--asset-licenses"]},
                                               .vendor = options["--vendor"]},
                                              options["--out"]);
            });
    if (!written) {
        logError("{}", written.error().message);
        return 1;
    }
    logInfo("package: {}", options["--out"]);
    return 0;
}

// SPDX-License-Identifier: Apache-2.0
// Standalone generic game player (RFC 0006 §3.6, F9): runs any game from its *.game.json and
// cooked assets without game-specific C++ code.
//
//   kagami_player [--game FILE.game.json] [--assets DIR] [--shaders DIR] [--hrtf FILE]
//                 [--windowed] [--locale CODE] [--input FILE] [--user-dir DIR]
//                 [--validation off|core|sync|gpuav] [--quality low|medium|high|ultra]
//                 [--scale SCALE] [--upscaler taau|fsr3|dlss|dlss-rr|fsr4|xess]
#include "arguments.hpp"
#include "package.hpp"
#include "runner.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/directories.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace kagami; // NOLINT(google-build-using-namespace): application entry point.

struct CliOptions {
    std::string gameFile;
    std::string assets;
#ifdef KAGAMI_SHADER_DIR
    std::string shaders = KAGAMI_SHADER_DIR;
#else
    std::string shaders;
#endif
#ifdef KAGAMI_DEFAULT_HRTF
    std::string hrtf = KAGAMI_DEFAULT_HRTF;
#else
    std::string hrtf;
#endif
    std::string input;
    std::string userDirectory;
    std::string locale;
    bool windowed = false;
    rhi::ValidationMode validation = rhi::ValidationMode::Off;
    std::optional<renderer::QualityTier> quality;
    std::optional<renderer::Upscaler> upscaler;
    std::optional<float> scale;
};

[[nodiscard]] std::string* textOption(CliOptions& options, std::string_view name) {
    const std::array<std::pair<std::string_view, std::string*>, 7> members{
        {{"--game", &options.gameFile},
         {"--assets", &options.assets},
         {"--shaders", &options.shaders},
         {"--hrtf", &options.hrtf},
         {"--input", &options.input},
         {"--user-dir", &options.userDirectory},
         {"--locale", &options.locale}}};
    for (const auto& [option, value] : members) {
        if (option == name) {
            return value;
        }
    }
    return nullptr;
}

[[nodiscard]] Result<CliOptions> parseOptions(std::span<const char* const> args) {
    CliOptions options;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view name = args[i];
        if (name == "--windowed") {
            options.windowed = true;
            continue;
        }
        if (i + 1 == args.size()) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("unknown option or missing value: {}", name));
        }
        const std::string_view value = args[++i];
        if (std::string* text = textOption(options, name)) {
            *text = value;
        } else if (const auto mode = app::parseValidation(value); name == "--validation" && mode) {
            options.validation = *mode;
        } else if (const auto tier = app::parseQuality(value); name == "--quality" && tier) {
            options.quality = tier;
        } else if (const auto upscaler = app::parseUpscaler(value);
                   name == "--upscaler" && upscaler) {
            options.upscaler = upscaler;
        } else if (const auto scale = app::parseNumber<float>(value);
                   name == "--scale" && scale && *scale >= 0.5F && *scale <= 1.0F) {
            options.scale = scale;
        } else {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("bad option: {} {}", name, value));
        }
    }
    if (options.gameFile.empty()) {
        if (!options.assets.empty()) {
            options.gameFile = (std::filesystem::path(options.assets) / "game.json").string();
        } else {
            return makeError(ErrorCode::InvalidArgument, "--game FILE.game.json is required");
        }
    }
    if (options.assets.empty()) {
        return makeError(ErrorCode::InvalidArgument, "--assets DIR is required");
    }
    if (options.shaders.empty()) {
        return makeError(ErrorCode::InvalidArgument, "--shaders DIR is required");
    }
    return options;
}

[[nodiscard]] std::string textOf(std::span<const std::byte> bytes) {
    std::string text(bytes.size(), '\0');
    std::ranges::transform(bytes, text.begin(),
                           [](std::byte byte) { return std::to_integer<char>(byte); });
    return text;
}

[[nodiscard]] Result<void> run(const CliOptions& cli) {
    auto game = platform::readFile(cli.gameFile).and_then([](const std::vector<std::byte>& bytes) {
        return exporter::parseGame(textOf(bytes));
    });
    if (!game) {
        return std::unexpected(game.error());
    }
    auto user = platform::userDirectories(game->id, cli.userDirectory);
    if (!user) {
        return std::unexpected(user.error());
    }
    runtime::Settings settings = runtime::loadSettings(player::settingsFile(*user));
    if (!cli.locale.empty()) {
        settings.locale = cli.locale;
    }
    settings.quality = cli.quality.value_or(settings.quality);
    settings.renderScale = cli.scale.value_or(settings.renderScale);
    settings.upscaler = cli.upscaler.value_or(settings.upscaler);
    return player::runWindowed({.game = std::move(*game),
                                .assets = cli.assets,
                                .shaders = cli.shaders,
                                .hrtf = cli.hrtf,
                                .user = std::move(*user),
                                .input = cli.input,
                                .windowed = cli.windowed,
                                .validation = cli.validation,
                                .settings = std::move(settings)});
}

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): only std::bad_alloc can escape, which terminates.
int main(int argc, char** argv) {
    const auto options =
        parseOptions(std::span<const char* const>(argv, static_cast<std::size_t>(argc)));
    if (!options) {
        logError("{}", options.error().message);
        return 2;
    }
    if (const auto result = run(*options); !result) {
        logError("{}", result.error().message);
        return 1;
    }
    return 0;
}

// SPDX-License-Identifier: Apache-2.0
// The gray-box diorama (docs/gameplay.md §11): a small game of two levels that uses every part of
// the gameplay framework, played in a window or from recorded input.
//
//   kagami_diorama [--windowed] [--locale en|zh] [--input TRACK.json]
//                  [--validation off|core|sync|gpuav] [--quality low|medium|high|ultra]
//                  [--scale SCALE] [--upscaler taau|fsr3|dlss|dlss-rr|fsr4|xess] [--perf
//                  WIDTHxHEIGHT]
//                  [--capture DIR --at SECONDS[,SECONDS...] [--page PAGE]] [--assets DIR]
//                  [--shaders DIR] [--user-dir DIR] [--selftest]
//
// The assets are a kagami_cook output of assets/diorama (the kagami_diorama_assets target).
// --input plays recorded input instead of the devices. --capture plays it offscreen, without
// waiting for real time, and writes the frames at the given times as DIR/<seconds>.png, at native
// resolution, with a page of the menu over them if --page names one. --perf plays it offscreen at
// that output size, one tick per frame, and logs the frame times. The render scale falls to hold
// the frame rate unless --scale fixes it. The files of the user lie in the directories of the
// platform, or below --user-dir; without a window only there.
// --locale, --quality, --scale and --upscaler replace what the settings of the user say.
#include "arguments.hpp"
#include "frame_times.hpp"
#include "game.hpp"
#include "play.hpp"
#include "self_test.hpp"

#include <kagami/agent_mcp/perception.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/directories.hpp>
#include <kagami/platform/system.hpp>

#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace kagami; // NOLINT(google-build-using-namespace): application entry point.

constexpr platform::Extent kCaptureExtent{1280, 720};
/// Frames rendered before a capture, so that the temporal history has settled.
constexpr std::uint64_t kSettleTicks = 48;

struct Options {
    diorama::Setup setup{.assets = KAGAMI_DIORAMA_ASSET_DIR,
                         .shaders = KAGAMI_SHADER_DIR,
                         .hrtf = KAGAMI_DEFAULT_HRTF};
    std::string assets;
    std::string userDirectory;
    std::string capture;
    std::vector<double> at; ///< Seconds, ascending.
    std::string page;       ///< Of the menu, over the captures.
    std::optional<platform::Extent> perf;
    bool selfTest = false;
    // Instead of the settings.
    std::string locale;
    std::optional<renderer::QualityTier> quality;
    std::optional<renderer::Upscaler> upscaler;
    std::optional<float> scale;
};

[[nodiscard]] Result<void> writeDisplay(const std::filesystem::path& path,
                                        const renderer::FrameReadback& frame) {
    // An SDR display word is RGBA8 in memory on the little-endian hosts that Kagami supports.
    static_assert(std::endian::native == std::endian::little);
    std::vector<std::uint8_t> rgba(frame.display.size() * sizeof(std::uint32_t));
    std::memcpy(rgba.data(), frame.display.data(), rgba.size());
    return agent_mcp::encodePng(frame.width, frame.height, rgba)
        .and_then([&](const std::vector<std::byte>& png) {
            return platform::writeFileAtomic(path, png);
        });
}

[[nodiscard]] Result<void> capture(diorama::Game& game, const Options& options) {
    std::error_code error;
    std::filesystem::create_directories(options.capture, error);
    if (error) {
        return makeError(ErrorCode::Io,
                         std::format("cannot create {}: {}", options.capture, error.message()));
    }
    diorama::updateLevel(game, diorama::kLoadAtOnce);
    game.menu->show(diorama::menuPageNamed(options.page).value_or(diorama::MenuPage::None));
    constexpr std::uint64_t kTickNanoseconds = 1'000'000'000 / runtime::World::kTicksPerSecond;
    std::uint64_t tick = 0;
    for (const double seconds : options.at) {
        const auto last =
            static_cast<std::uint64_t>(std::llround(seconds * runtime::World::kTicksPerSecond));
        if (tick > last) {
            continue;
        }
        for (; tick <= last; ++tick) {
            diorama::applyInput(game, 0);
            game.world->tick();
            diorama::updateLevel(game, diorama::kLoadAtOnce);
            if (tick + kSettleTicks < last) {
                continue;
            }
            const bool shown = tick == last;
            if (shown) {
                // Requests the glyphs that this frame is the first to show.
                diorama::buildUi(game, kCaptureExtent, 1.0);
                game.glyphs->waitForGlyphs();
            }
            const renderer::FrameTarget target{.extent = kCaptureExtent,
                                               .readbacks = shown ? renderer::Readback::Display
                                                                  : renderer::Readback::None};
            auto rendered = game.device->beginFrame().and_then(
                [&] { return diorama::renderWorld(game, target, 1.0, kTickNanoseconds); });
            if (!rendered) {
                return rendered;
            }
        }
        const auto frame = game.renderer->readback();
        if (!frame) {
            return std::unexpected(frame.error());
        }
        const auto path = std::filesystem::path(options.capture) / std::format("{}.png", seconds);
        if (auto written = writeDisplay(path, *frame); !written) {
            return written;
        }
    }
    return game.device->waitIdle();
}

/// Plays the recorded input in frames of one tick each, as fast as they come.
[[nodiscard]] Result<void> measure(diorama::Game& game, const std::filesystem::path& hrtf,
                                   platform::Extent extent, std::uint64_t ticks) {
    constexpr std::uint64_t kWarmupFrames = 60;
    constexpr std::uint64_t kTickNanoseconds = 1'000'000'000 / runtime::World::kTicksPerSecond;
    auto sound = app::openSound(*game.jobs, hrtf);
    if (!sound) {
        return std::unexpected(sound.error());
    }
    game.sound = std::move(*sound);
    diorama::FrameTimes times;
    diorama::updateLevel(game, diorama::kLoadAtOnce);
    for (std::uint64_t i = 0; i < ticks; ++i) {
        const std::uint64_t start = platform::monotonicNanoseconds();
        diorama::applyInput(game, 0);
        game.world->tick();
        const std::uint64_t ticked = platform::monotonicNanoseconds();
        diorama::updateLevel(game, diorama::kLoadAtOnce);
        if (auto begun = game.device->beginFrame(); !begun) {
            return begun;
        }
        const std::uint64_t begun = platform::monotonicNanoseconds();
        if (auto rendered = diorama::renderWorld(game, {.extent = extent}, 1.0, kTickNanoseconds);
            !rendered) {
            return rendered;
        }
        const std::uint64_t end = platform::monotonicNanoseconds();
        if (i >= kWarmupFrames) {
            times.record(game.renderer->stats(), game.device->timestampPeriod(),
                         static_cast<double>((ticked - start) + (end - begun)) * 1e-6);
        }
    }
    times.report(extent);
    return game.device->waitIdle();
}

[[nodiscard]] std::optional<platform::Extent> parseExtent(std::string_view text) {
    const std::size_t x = text.find('x');
    if (x == std::string_view::npos) {
        return std::nullopt;
    }
    const auto width = app::parseNumber<std::uint32_t>(text.substr(0, x));
    const auto height = app::parseNumber<std::uint32_t>(text.substr(x + 1));
    if (!width || !height || *width == 0 || *height == 0) {
        return std::nullopt;
    }
    return platform::Extent{*width, *height};
}

[[nodiscard]] Result<std::vector<double>> parseTimes(std::string_view text) {
    std::vector<double> times;
    for (const auto part : std::views::split(text, ',')) {
        const auto seconds = app::parseNumber<double>(std::string_view(part.begin(), part.end()));
        if (!seconds || !(times.empty() ? *seconds >= 0.0 : *seconds > times.back()) ||
            *seconds > 3600.0) {
            return makeError(ErrorCode::InvalidArgument, "--at needs ascending seconds");
        }
        times.push_back(*seconds);
    }
    return times;
}

/// The member that the option `name` sets as it is, or null.
[[nodiscard]] std::string* textOption(Options& options, std::string_view name) {
    const std::array<std::pair<std::string_view, std::string*>, 7> members{
        {{"--locale", &options.locale},
         {"--page", &options.page},
         {"--input", &options.setup.input},
         {"--capture", &options.capture},
         {"--assets", &options.assets},
         {"--shaders", &options.setup.shaders},
         {"--user-dir", &options.userDirectory}}};
    for (const auto& [option, text] : members) {
        if (option == name) {
            return text;
        }
    }
    return nullptr;
}

/// Checks what belongs together, and fills in what follows from it.
[[nodiscard]] Result<Options> complete(Options options) {
    if (options.capture.empty() != options.at.empty()) {
        return makeError(ErrorCode::InvalidArgument, "--capture and --at need each other");
    }
    if (options.perf && (options.setup.input.empty() || !options.capture.empty())) {
        return makeError(ErrorCode::InvalidArgument, "--perf needs --input and no --capture");
    }
    if (!options.assets.empty()) {
        options.setup.assets = options.assets;
    }
    options.setup.window = options.capture.empty() && !options.perf && !options.selfTest;
    if (!options.page.empty() &&
        (options.capture.empty() || !diorama::menuPageNamed(options.page))) {
        return makeError(ErrorCode::InvalidArgument, "--page needs a page and --capture");
    }
    // Runs without a window leave the files of the user alone.
    if (options.setup.window || !options.userDirectory.empty()) {
        auto user = platform::userDirectories(diorama::kApplicationId, options.userDirectory);
        if (!user) {
            return std::unexpected(user.error());
        }
        options.setup.user = std::move(*user);
    }
    runtime::Settings& settings = options.setup.settings;
    if (options.setup.window) {
        settings = runtime::loadSettings(diorama::settingsFile(*options.setup.user));
    } else {
        settings.locale = "en";
        settings.renderScale = options.capture.empty() ? 0.0F : 1.0F;
    }
    if (!options.locale.empty()) {
        settings.locale = options.locale;
    }
    settings.quality = options.quality.value_or(settings.quality);
    settings.renderScale = options.scale.value_or(settings.renderScale);
    settings.upscaler = options.upscaler.value_or(settings.upscaler);
    return options;
}

[[nodiscard]] Result<Options> parseOptions(std::span<const char* const> args) {
    Options options;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view name = args[i];
        if (name == "--windowed") {
            options.setup.windowed = true;
            continue;
        }
        if (name == "--selftest") {
            options.selfTest = true;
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
            options.setup.validation = *mode;
        } else if (const auto tier = app::parseQuality(value); name == "--quality" && tier) {
            options.quality = tier;
        } else if (const auto upscaler = app::parseUpscaler(value);
                   name == "--upscaler" && upscaler) {
            options.upscaler = upscaler;
        } else if (const auto scale = app::parseNumber<float>(value);
                   name == "--scale" && scale && *scale >= 0.5F && *scale <= 1.0F) {
            options.scale = scale;
        } else if (const auto extent = parseExtent(value); name == "--perf" && extent) {
            options.perf = extent;
        } else if (name == "--at") {
            auto times = parseTimes(value);
            if (!times) {
                return std::unexpected(times.error());
            }
            options.at = std::move(*times);
        } else {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("bad option: {} {}", name, value));
        }
    }
    return complete(std::move(options));
}

[[nodiscard]] Result<void> run(diorama::Game& game, const Options& options) {
    if (options.selfTest) {
        return diorama::selfTest(game, options.setup);
    }
    if (options.perf && game.track) {
        return measure(game, options.setup.hrtf, *options.perf, game.track->ticks());
    }
    return options.capture.empty() ? diorama::play(game) : capture(game, options);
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
    const auto result =
        diorama::open(options->setup).and_then([&](const std::unique_ptr<diorama::Game>& game) {
            return run(*game, *options).transform([&] { diorama::savePipelines(*game); });
        });
    if (!result) {
        logError("{}", result.error().message);
        return 1;
    }
    return 0;
}

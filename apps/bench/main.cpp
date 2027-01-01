// SPDX-License-Identifier: Apache-2.0
// Plays the fixed shots of a benchmark and measures speed and picture (docs/bench.md):
//
//   kagami_bench [--plan FILE.bench.json] [--assets DIR] [--game FILE.game.json] [--out DIR]
//                [--tests NAME,NAME] [--quality low|medium|high|ultra] [--scale SCALE|auto]
//                [--fps RATE] [--width PIXELS] [--height PIXELS] [--upscaler oidn|dlss-rr]
//                [--samples N] [--references DIR] [--shaders DIR]
//                [--validation off|core|sync|gpuav]
//   kagami_bench --watch [the options above]: plays them in a window, in real time, beside the
//                counters of the frame, and measures nothing. Space stops the time, N goes on to
//                the next test, F3 hides the counters, Escape ends.
#include "arguments.hpp"
#include "report.hpp"
#include "run.hpp"
#include "watch.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <ranges>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

namespace {

using namespace kagami; // NOLINT(google-build-using-namespace): application entry point.

/// The value of `name` if `out` can hold it: whether that is so.
template <typename T>
[[nodiscard]] bool within(std::string_view text, T least, T most, T& out) {
    const auto value = app::parseNumber<T>(text);
    if (!value || !(*value >= least && *value <= most)) {
        return false;
    }
    out = *value;
    return true;
}

[[nodiscard]] bool setNumber(bench::Options& o, std::string_view name, std::string_view value) {
    if (name == "--width" || name == "--height") {
        std::uint32_t& size = name == "--width" ? o.width : o.height;
        return within(value, 320U, 7680U, size) && size % 2 == 0;
    }
    if (name == "--scale") {
        if (value == "auto") {
            o.scale = 0.0F;
            return true;
        }
        return within(value, 0.3125F, 1.0F, o.scale);
    }
    return (name == "--fps" && within(value, 10.0F, 500.0F, o.fps)) ||
           (name == "--samples" && within(value, 0U, 65'536U, o.samples) && o.samples % 2 == 0);
}

[[nodiscard]] bool setText(bench::Options& o, std::string_view name, std::string_view value) {
    for (const auto& [option, text] : {std::pair<std::string_view, std::string*>{"--plan", &o.plan},
                                       {"--assets", &o.assets},
                                       {"--game", &o.game},
                                       {"--shaders", &o.shaders}}) {
        if (option == name) {
            *text = value;
            return true;
        }
    }
    if (name == "--out" || name == "--references") {
        (name == "--out" ? o.out : o.references) = value;
        return true;
    }
    if (name == "--tests") {
        for (const auto part : std::views::split(value, ',')) {
            o.only.emplace_back(std::string_view(part));
        }
        return true;
    }
    return false;
}

[[nodiscard]] bool setChoice(bench::Options& o, std::string_view name, std::string_view value) {
    if (const auto tier = app::parseQuality(value); name == "--quality" && tier) {
        o.quality = *tier;
        return true;
    }
    if (const auto upscaler = app::parseUpscaler(value); name == "--upscaler" && upscaler) {
        o.upscaler = *upscaler;
        return true;
    }
    if (const auto mode = app::parseValidation(value); name == "--validation" && mode) {
        o.validation = *mode;
        return true;
    }
    return false;
}

[[nodiscard]] Result<bench::Options> parse(std::span<const char* const> args) {
    const std::filesystem::path home = KAGAMI_BENCH_DIR;
    bench::Options o;
    o.assets = (home / "bistro").string();
    o.shaders = KAGAMI_SHADER_DIR;
    o.plan = KAGAMI_BENCH_PLAN;
    o.out = home / "results";
    o.references = home / "references";
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view name = args[i];
        if (name == "--watch") {
            o.watch = true;
            continue;
        }
        const std::string_view value = ++i < args.size() ? args[i] : "";
        if (value.empty() || (!setText(o, name, value) && !setNumber(o, name, value) &&
                              !setChoice(o, name, value))) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("bad option: {} {}", name, value));
        }
    }
    return o;
}

[[nodiscard]] Result<bench::Plan> loadPlan(const bench::Options& options) {
    auto plan = platform::readFile(options.plan).and_then([](const std::vector<std::byte>& bytes) {
        std::string text(bytes.size(), '\0');
        std::ranges::transform(bytes, text.begin(),
                               [](std::byte b) { return std::to_integer<char>(b); });
        return bench::parsePlan(text);
    });
    for (const std::string& name : options.only) {
        if (plan && !std::ranges::contains(plan->tests, name, &bench::Test::name)) {
            return makeError(ErrorCode::NotFound, std::format("no test \"{}\"", name));
        }
    }
    return plan;
}

[[nodiscard]] Result<void> benchmark(const bench::Options& options) {
    const auto plan = loadPlan(options);
    if (!plan) {
        return std::unexpected(plan.error());
    }
    if (options.watch) {
        return bench::watch(options, *plan);
    }
    for (const auto& directory : {options.out, options.references}) {
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (error) {
            return makeError(ErrorCode::Io,
                             std::format("{}: {}", directory.string(), error.message()));
        }
    }
    return bench::run(options, *plan).and_then([&](const bench::Results& results) {
        return bench::writeReport(options, *plan, results);
    });
}

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): only std::bad_alloc can escape, which terminates.
int main(int argc, char** argv) {
    const auto options = parse(std::span<const char* const>(argv, static_cast<std::size_t>(argc)));
    if (!options) {
        logError("{}", options.error().message);
        return 2;
    }
    if (const auto done = benchmark(*options); !done) {
        logError("{}", done.error().message);
        return 1;
    }
    if (!options->watch) {
        logInfo("report: {}", (options->out / "index.html").string());
    }
    return 0;
}

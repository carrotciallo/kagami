// SPDX-License-Identifier: Apache-2.0
#include "options.hpp"

#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <system_error>
#include <utility>

namespace kagami::mirror0 {
namespace {

[[nodiscard]] std::optional<renderer::GiRate> parseGiRate(std::string_view text) {
    if (text == "full") {
        return renderer::GiRate::Full;
    }
    if (text == "checkerboard") {
        return renderer::GiRate::Checkerboard;
    }
    if (text == "quarter") {
        return renderer::GiRate::Quarter;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<renderer::FogGrid> parseFogGrid(std::string_view text) {
    if (text == "high") {
        return renderer::FogGrid::High;
    }
    if (text == "medium") {
        return renderer::FogGrid::Medium;
    }
    if (text == "ultra") {
        return renderer::FogGrid::Ultra;
    }
    return std::nullopt;
}

/// The boolean field a valueless option sets, or null.
[[nodiscard]] bool* flagOption(Options& options, std::string_view arg) {
#ifdef KAGAMI_EDITOR_TRIAL
    if (arg == "--editor-trial") {
        return &options.editorTrial;
    }
#endif
    if (arg == "--fixed-scale") {
        return &options.fixedScale;
    }
    if (arg == "--benchmark") {
        return &options.benchmark;
    }
    if (arg == "--exr") {
        return &options.exr;
    }
    if (arg == "--offscreen") {
        return &options.offscreen;
    }
    if (arg == "--mcp") {
        return &options.mcp;
    }
    if (arg == "--hdr") {
        return &options.hdr;
    }
    if (arg == "--frame-generation") {
        return &options.frameGeneration;
    }
    if (arg == "--animate") {
        return &options.animate;
    }
    return nullptr;
}

/// The string field a text-valued option sets, or null.
[[nodiscard]] std::string* textOption(Options& options, std::string_view arg) {
    if (arg == "--assets") {
        return &options.assets;
    }
    if (arg == "--shaders") {
        return &options.shaders;
    }
    if (arg == "--scene") {
        return &options.scene;
    }
    if (arg == "--project") {
        return &options.project;
    }
    if (arg == "--capture") {
        return &options.capture;
    }
    if (arg == "--sequence") {
        return &options.sequence;
    }
    if (arg == "--out") {
        return &options.sequenceOutput;
    }
    if (arg == "--camera-path") {
        return &options.cameraPath;
    }
    if (arg == "--dump-denoiser") {
        return &options.dumpSeed;
    }
    return nullptr;
}

/// --memory: whether the value selects the 12 GB tier.
[[nodiscard]] std::optional<bool> parseMemory(std::string_view text) {
    if (text == "8gb" || text == "12gb") {
        return text == "12gb";
    }
    return std::nullopt;
}

/// --pan limit: one turn per second.
constexpr float kMaxPanRate = 6.2831853F;

/// A post-processing intensity in [0, 1].
[[nodiscard]] std::optional<float> parseIntensity(std::string_view text) {
    const auto value = app::parseNumber<float>(text);
    return value && *value >= 0.0F && *value <= 1.0F ? value : std::nullopt;
}

/// The post-processing intensity a numeric option sets, or null.
[[nodiscard]] float* postOption(Options& options, std::string_view arg) {
    if (arg == "--bloom") {
        return &options.bloom;
    }
    if (arg == "--flare") {
        return &options.flare;
    }
    if (arg == "--glare") {
        return &options.glare;
    }
    if (arg == "--vignette") {
        return &options.vignette;
    }
    return nullptr;
}

/// Parses a --look, --drt or --memory value into `options`: null if `arg` is none of them, else
/// the value's validity.
[[nodiscard]] std::optional<bool> choiceOption(Options& options, std::string_view arg,
                                               std::string_view value) {
    if (arg == "--memory") {
        const auto tier12Gb = parseMemory(value);
        options.memory12Gb = tier12Gb.value_or(false);
        return tier12Gb.has_value();
    }
    if (arg == "--upscaler") {
        const auto upscaler = app::parseUpscaler(value);
        options.upscaler = upscaler.value_or(renderer::Upscaler::Taau);
        return upscaler.has_value();
    }
    if (arg == "--look") {
        const auto look = app::parseLook(value);
        options.look = look.value_or(renderer::DrtLook::Aces);
        return look.has_value();
    }
    using renderer::DrtPreset;
    if (arg == "--drt") {
        constexpr std::array<std::pair<std::string_view, DrtPreset>, 6> kPresets{
            {{"hdr500", DrtPreset::Hdr500},
             {"hdr1000", DrtPreset::Hdr1000},
             {"hdr2000", DrtPreset::Hdr2000},
             {"hdr4000", DrtPreset::Hdr4000},
             {"hdr1000-rec2020", DrtPreset::Hdr1000Rec2020},
             {"matched", DrtPreset::Matched}}};
        for (const auto& [name, preset] : kPresets) {
            if (name == value) {
                options.drt = preset;
                options.drtSet = true;
                return true;
            }
        }
        return false;
    }
    return std::nullopt;
}

[[nodiscard]] Result<Options> validateProject(Options options) {
    if (options.project.empty()) {
        return options;
    }
    if (!options.mcp) {
        return makeError(ErrorCode::InvalidArgument, "--project requires --mcp");
    }
    std::error_code error;
    if (!std::filesystem::is_directory(options.project, error)) {
        return makeError(ErrorCode::InvalidArgument,
                         "--project is not a directory: " + options.project);
    }
    return options;
}

[[nodiscard]] Result<Options> validatePlayback(Options options) {
    if (options.exr && options.sequenceOutput.empty()) {
        return makeError(ErrorCode::InvalidArgument, "--exr requires --out");
    }
    if (options.sequence.empty()) {
        if (options.benchmark || !options.sequenceOutput.empty()) {
            return makeError(ErrorCode::InvalidArgument,
                             "--out and --benchmark require --sequence");
        }
    } else {
        if (options.benchmark == !options.sequenceOutput.empty() || options.mcp || options.perf ||
            !options.capture.empty() || options.frames != 0 || options.hdr || options.pan != 0.0F ||
            !options.cameraPath.empty() || !options.dumpSeed.empty() || options.drtSet) {
            return makeError(ErrorCode::InvalidArgument,
                             "--sequence requires exactly one of --out or --benchmark, and no "
                             "other playback or capture option");
        }
        // The vendor paths can fall back during dispatch; a deterministic comparison must not
        // report their fallback as a successful run of the selected upscaler.
        if (options.upscaler != renderer::Upscaler::Taau &&
            options.upscaler != renderer::Upscaler::Fsr3) {
            return makeError(ErrorCode::Unsupported, "--sequence supports --upscaler taau or fsr3");
        }
        options.offscreen = true;
    }
    return options;
}

[[nodiscard]] std::optional<double> parseFiniteDouble(std::string_view text) {
    const auto value = app::parseNumber<double>(text);
    return value && std::isfinite(*value) ? value : std::nullopt;
}

[[nodiscard]] Result<Options> validateTrial(Options options) {
    if (options.editorTrial && (options.offscreen || options.mcp || !options.sequence.empty())) {
        return makeError(
            ErrorCode::InvalidArgument,
            "--editor-trial requires an interactive window without MCP or sequence playback");
    }
    return options;
}

} // namespace

Result<Options> parseOptions(std::span<const char* const> args) {
    Options options;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        const std::string_view next = i + 1 < args.size() ? args[i + 1] : std::string_view{};
        bool consumed = true;
        bool valid = true;
        if (bool* flag = flagOption(options, arg)) {
            *flag = true;
            consumed = false;
        } else if (arg == "--perf") {
            options.perf = true;
            options.offscreen = true;
            consumed = false;
        } else if (arg == "--frames") {
            const auto n = app::parseNumber<std::uint64_t>(next);
            valid = n.has_value();
            options.frames = n.value_or(0);
        } else if (arg == "--origin-km") {
            const auto km = parseFiniteDouble(next);
            valid = km.has_value();
            options.originKm = km.value_or(0.0);
        } else if (arg == "--validation") {
            const auto mode = app::parseValidation(next);
            valid = mode.has_value();
            options.validation = mode.value_or(rhi::ValidationMode::Off);
        } else if (arg == "--quality") {
            // Later flags can override individual settings.
            const auto tier = app::parseQuality(next);
            valid = tier.has_value();
            const auto selected = tier.value_or(renderer::QualityTier::High);
            options.giRate = renderer::qualityGiRate(selected);
            options.fogGrid = renderer::qualityFogGrid(selected);
            options.subsurface = selected >= renderer::QualityTier::High;
            options.ultraTransmission = selected == renderer::QualityTier::Ultra;
        } else if (arg == "--gi-rate") {
            const auto rate = parseGiRate(next);
            valid = rate.has_value();
            options.giRate = rate.value_or(renderer::GiRate::Full);
        } else if (arg == "--fog-grid") {
            const auto grid = parseFogGrid(next);
            valid = grid.has_value();
            options.fogGrid = grid.value_or(renderer::FogGrid::High);
        } else if (arg == "--pan") {
            const auto rate = app::parseNumber<float>(next);
            valid = rate && std::abs(*rate) <= kMaxPanRate;
            options.pan = rate.value_or(0.0F);
        } else if (float* intensity = postOption(options, arg)) {
            const auto value = parseIntensity(next);
            valid = value.has_value();
            *intensity = value.value_or(0.0F);
        } else if (const auto choice = choiceOption(options, arg, next)) {
            valid = *choice;
        } else if (std::string* text = textOption(options, arg)) {
            *text = next;
        } else {
            return makeError(ErrorCode::InvalidArgument, "unknown argument: " + std::string(arg));
        }
        if (!valid || (consumed && next.empty())) {
            return makeError(ErrorCode::InvalidArgument, "bad value for " + std::string(arg));
        }
        i += consumed ? 1 : 0;
    }
    options.offscreen = options.offscreen || !options.capture.empty();
    return validateProject(std::move(options)).and_then(validatePlayback).and_then(validateTrial);
}

} // namespace kagami::mirror0

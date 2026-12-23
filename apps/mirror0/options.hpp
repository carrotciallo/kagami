// SPDX-License-Identifier: Apache-2.0
#pragma once

// The command line of the viewer; main.cpp documents it.

#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>

#include <charconv>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace kagami::mirror0 {

struct Options {
    bool offscreen = false;
    bool mcp = false;
    bool hdr = false;
    bool perf = false;        ///< A4 measurement: implies --offscreen.
    bool fixedScale = false;  ///< --perf: no dynamic resolution, to compare costs.
    bool rr = false;          ///< Request native-resolution ray reconstruction.
    bool animate = false;     ///< --capture: Temporal frames tick the simulation.
    float pan = 0.0F;         ///< --capture: camera yaw rate over the Temporal frames, rad/s.
    std::uint64_t frames = 0; ///< 0: unlimited (--capture: the Converge frame count).
    double originKm = 0.0;
    rhi::ValidationMode validation = rhi::ValidationMode::Off;
    renderer::GiRate giRate = renderer::GiRate::Full;
    renderer::FogGrid fogGrid = renderer::FogGrid::High;
    bool subsurface = true;         ///< Ray-traced SSS (High and Ultra; docs/rendering.md §14).
    bool ultraTransmission = false; ///< Rough-glass and dispersion paths (Ultra; §9.2).
    float bloom = 0.0F;
    float flare = 0.0F;
    float glare = 0.0F;
    float vignette = 0.0F;
    renderer::DrtLook look = renderer::DrtLook::Aces;
    renderer::DrtPreset drt = renderer::DrtPreset::Hdr1000Rec2020;
    bool drtSet = false;
    bool memory12Gb = false; ///< --memory 12gb: the 12 GB memory tier instead of the 8 GB baseline.
    std::string assets = KAGAMI_MIRROR0_ASSET_DIR;
    std::string shaders = KAGAMI_SHADER_DIR;
    std::string scene = "mirror0";
    std::string capture;  ///< Gallery output directory; empty: no capture.
    std::string dumpSeed; ///< --capture: the denoiser dump's seed; empty: no dump.
    std::string sequence;
    std::string sequenceOutput;
    bool benchmark = false;
    std::string cameraPath; ///< --perf: the camera path replayed for G-budget; empty: A4.
    /// Textures and mesh pages stream (docs/geometry.md §6) in windows and on camera paths. MCP
    /// views, captures, sequences and A4 render from a fully resident scene.
    [[nodiscard]] bool streaming() const noexcept {
        return !cameraPath.empty() || (!offscreen && !mcp);
    }
};

/// The whole of `text` as a number.
template <typename T>
[[nodiscard]] std::optional<T> parseNumber(std::string_view text) {
    T value{};
    const char* last = std::to_address(text.end());
    const auto [end, error] = std::from_chars(std::to_address(text.begin()), last, value);
    return error == std::errc{} && end == last ? std::optional(value) : std::nullopt;
}

[[nodiscard]] Result<Options> parseOptions(std::span<const char* const> args);

} // namespace kagami::mirror0

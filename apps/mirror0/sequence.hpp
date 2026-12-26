// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/camera_track.hpp>
#include <kagami/runtime/world.hpp>

#include <filesystem>
#include <string>

namespace kagami::mirror0 {

/// Post-processing of the shots whose track leaves it out: the command line's.
struct SequencePost {
    float bloom = 0.0F;
    float flare = 0.0F;
    float glare = 0.0F;
    float vignette = 0.0F;
    renderer::DrtLook look = renderer::DrtLook::Aces;
};

/// `track` is the path of a JSON source (`*.json`) or the name of a cooked track in `assets`.
[[nodiscard]] Result<runtime::CameraTrack> loadTrack(const std::string& track,
                                                     const std::filesystem::path& assets);
[[nodiscard]] Result<void> prepareSequenceOutput(const std::filesystem::path& dir);

struct SequenceOutput {
    std::filesystem::path dir; ///< Of the display PNGs and the timings; empty: a benchmark.
    bool exr = false;          ///< Writes the scene radiance before the DRT as linear EXRs too.
};
/// Each record of the track is a frame. With `animated`, that world runs on by the time of a frame
/// between two of them; without, everything stays where it is.
[[nodiscard]] Result<void> playSequence(const runtime::CameraTrack& track,
                                        const SequencePost& defaults, const SequenceOutput& output,
                                        agent_mcp::Session& session, renderer::Renderer& renderer,
                                        rhi::Device& device, renderer::Upscaler upscaler,
                                        runtime::World* animated);

} // namespace kagami::mirror0

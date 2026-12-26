// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

namespace kagami::mirror0 {

/// Post-processing of a shot; what its track leaves out comes from the command line.
struct SequencePost {
    float bloom = 0.0F;
    float flare = 0.0F;
    float glare = 0.0F;
    float vignette = 0.0F;
    renderer::DrtLook look = renderer::DrtLook::Aces;
};

struct SequenceShot {
    SequencePost post;
    std::optional<agent_mcp::Session::ViewSun> sun; ///< Absent: the scene's.
};

struct SequenceFrame {
    renderer::CameraDesc camera;
    std::size_t shot = 0; ///< Index into Sequence::shots.
    bool cut = false;
};

struct Sequence {
    double fps = 24.0;
    std::vector<SequenceShot> shots;
    std::vector<SequenceFrame> frames;
};

[[nodiscard]] Result<Sequence> parseSequence(std::string_view json, const SequencePost& defaults);
[[nodiscard]] Result<Sequence> loadSequence(const std::filesystem::path& path,
                                            const SequencePost& defaults);
[[nodiscard]] Result<void> prepareSequenceOutput(const std::filesystem::path& dir);

struct SequenceOutput {
    std::filesystem::path dir; ///< Of the display PNGs and the timings; empty: a benchmark.
    bool exr = false;          ///< Writes the scene radiance before the DRT as linear EXRs too.
};
[[nodiscard]] Result<void> playSequence(const Sequence& sequence, const SequenceOutput& output,
                                        agent_mcp::Session& session, renderer::Renderer& renderer,
                                        rhi::Device& device, renderer::Upscaler upscaler);

} // namespace kagami::mirror0

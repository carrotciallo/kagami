// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>

#include <filesystem>
#include <string_view>
#include <vector>

namespace kagami::mirror0 {

struct SequenceFrame {
    renderer::CameraDesc camera;
    bool cut = false;
};

struct Sequence {
    double fps = 24.0;
    std::vector<SequenceFrame> frames;
};

[[nodiscard]] Result<Sequence> parseSequence(std::string_view json);
[[nodiscard]] Result<Sequence> loadSequence(const std::filesystem::path& path);
[[nodiscard]] Result<void> prepareSequenceOutput(const std::filesystem::path& dir);
[[nodiscard]] Result<void> playSequence(const Sequence& sequence, const std::filesystem::path& dir,
                                        agent_mcp::Session& session, renderer::Renderer& renderer,
                                        rhi::Device& device, renderer::Upscaler upscaler);

} // namespace kagami::mirror0

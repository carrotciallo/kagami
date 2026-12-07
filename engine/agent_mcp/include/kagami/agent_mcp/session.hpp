// SPDX-License-Identifier: Apache-2.0
#pragma once

// Mirror-0 MCP session (docs/prototype.md §3.4): JSON-RPC 2.0 messages in, responses out. The
// host calls handle() only at frame boundaries, so every scene edit lands between two frames
// (Charter §21.2). Captures and picks render their own offscreen frames synchronously, which
// also keeps simulation ticks paused while they accumulate.

#include <kagami/core/error.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/world.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::agent_mcp {

/// What the session acts on; all owned by the host and outliving the session.
struct SessionTargets {
    rhi::Device* device = nullptr;
    renderer::Renderer* renderer = nullptr;
    runtime::World* world = nullptr;
    runtime::AssetLibrary* assets = nullptr;
    runtime::FrameBuilder* builder = nullptr;
};

/// A tool result before JSON-RPC framing.
struct ToolOutput {
    std::string json; ///< Structured result (also sent as the text content).
    struct Image {
        std::string mimeType;
        std::string base64;
    };
    std::vector<Image> images;
    bool isError = false;
};

class Session {
public:
    explicit Session(const SessionTargets& targets) noexcept : targets_(targets) {}

    /// Handles one JSON-RPC 2.0 message; returns the response line, or nothing for a
    /// notification.
    [[nodiscard]] std::optional<std::string> handle(std::string_view message);

    /// Runs one tool directly (tests and the host's scripted runs).
    [[nodiscard]] ToolOutput callTool(std::string_view name, std::string_view argumentsJson);

    /// Renders one offscreen frame of the session view at the capture extent.
    [[nodiscard]] Result<renderer::FrameReadback> renderView(renderer::Readback readbacks,
                                                             std::array<std::uint32_t, 2> pickPixel,
                                                             renderer::Accumulation accumulation,
                                                             bool forceReset);

    [[nodiscard]] platform::Extent extent() const noexcept { return extent_; }
    /// Sets the offscreen view extent (captures may change it again).
    void setExtent(platform::Extent extent) noexcept { extent_ = extent; }

private:
    struct ToolCall;
    [[nodiscard]] ToolOutput describe() const;
    [[nodiscard]] ToolOutput transaction(std::string_view name) const;
    [[nodiscard]] ToolOutput spawn(const ToolCall& call) const;
    [[nodiscard]] ToolOutput remove(const ToolCall& call) const;
    [[nodiscard]] ToolOutput setTransform(const ToolCall& call) const;
    [[nodiscard]] ToolOutput setLight(const ToolCall& call) const;
    [[nodiscard]] ToolOutput setCamera(const ToolCall& call) const;
    [[nodiscard]] ToolOutput capture(const ToolCall& call);
    [[nodiscard]] ToolOutput pick(const ToolCall& call);
    [[nodiscard]] Result<void> resize(const ToolCall& call);

    SessionTargets targets_;
    platform::Extent extent_{960, 540};
};

} // namespace kagami::agent_mcp

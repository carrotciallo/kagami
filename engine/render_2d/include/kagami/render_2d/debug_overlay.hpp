// SPDX-License-Identifier: Apache-2.0
#pragma once

// Developer windows over the frame (docs/ui.md §7). The implementation is the separate target
// kagami_debug_overlay, which exists only with the CMake option KAGAMI_DEBUG_OVERLAY; release
// builds leave it out.

#include <kagami/core/error.hpp>
#include <kagami/platform/input.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace kagami::render_2d {

/// Immediate-mode windows: call push() with the input since the last frame, begin(), the widgets,
/// then record(), once each per device frame.
class DebugOverlay {
public:
    struct Row {
        std::string name;
        std::string value;
    };

    /// `shaderDirectory` holds the compiled shaders/ modules. The device outlives the overlay.
    [[nodiscard]] static Result<std::unique_ptr<DebugOverlay>>
    create(rhi::Device& device, std::string_view shaderDirectory);
    ~DebugOverlay();
    DebugOverlay(const DebugOverlay&) = delete;
    DebugOverlay& operator=(const DebugOverlay&) = delete;
    DebugOverlay(DebugOverlay&&) = delete;
    DebugOverlay& operator=(DebugOverlay&&) = delete;

    /// True if the application must not act on the event: a press, scroll or text the windows take.
    /// Releases and pointer motion always pass, so nothing stays held.
    bool push(const platform::WindowEventPayload& event);
    /// When present, pass the state to Window::setTextInput.
    [[nodiscard]] std::optional<platform::TextInputState> takeTextInputState();

    /// Starts a frame, `seconds` after the last one.
    void begin(platform::ResizeEvent viewport, float seconds);

    /// Opens a window of an initial size in logical pixels. False: it is collapsed and shows
    /// nothing. Call endWindow() either way.
    bool beginWindow(const char* title, float width, float height);
    void endWindow();
    /// A collapsible heading, open at first; false while it is collapsed.
    bool section(const char* title);
    void text(std::string_view text);
    void table(const char* id, std::span<const Row> rows);
    /// A line graph from 0 to `maximum`, with `caption` over it.
    void plot(const char* caption, std::span<const float> values, float maximum);
    /// Edits NUL-terminated text in place; `hint` shows while it is empty. True if it changed.
    bool input(const char* hint, std::span<char> text);

    /// Ends the frame and declares the pass that draws the windows over `target`
    /// (UIColorAndAlpha, RGBA16F), which `load` clears first or keeps. Returns the target's new
    /// version, or `target` when no window is open.
    [[nodiscard]] Result<rg::TextureId> record(rg::RenderGraph& graph, rg::TextureId target,
                                               platform::Extent extent, rhi::LoadOp load);

private:
    struct Impl;
    explicit DebugOverlay(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::render_2d

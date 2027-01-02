// SPDX-License-Identifier: Apache-2.0
#pragma once

// Internal standalone player host state and startup helpers shared by runner.cpp and host.cpp.

#include "loading_screen.hpp"
#include "play_session.hpp"
#include "runner.hpp"
#include "sound.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/render_2d/glyph_atlas.hpp>
#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/save_files.hpp>
#include <kagami/runtime/settings.hpp>
#include <kagami/runtime/ui_fonts.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <string_view>

namespace kagami::player {

struct Arrival {
    bool play = false;
    std::optional<runtime::SaveFile> save;
};

/// Members ordered so reverse destruction releases session, UI, audio, renderer, device, window.
struct Host {
    std::unique_ptr<JobSystem> jobs;
    std::unique_ptr<platform::Window> window;
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<renderer::Renderer> renderer;
    std::unique_ptr<runtime::AssetLibrary> assets;
    std::unique_ptr<runtime::SimulationLibrary> library;
    std::unique_ptr<runtime::UiFonts> fonts;
    std::unique_ptr<render_2d::GlyphAtlas> glyphs;
    std::unique_ptr<render_2d::QuadBatcher> quads;
    std::unique_ptr<runtime::FrameBuilder> builder;
    std::unique_ptr<app::LoadingScreen> loading;
    std::unique_ptr<app::Sound> sound;
    std::unique_ptr<platform::Gamepads> gamepads;
    std::unique_ptr<PlaySession> session;

    rhi::SwapchainHandle swapchain;
    std::optional<rhi::DisplayEncoding> loggedEncoding;
    std::optional<platform::DisplayColorInfo> loggedDisplay;
    runtime::Settings applied;
    runtime::Settings kept;
    std::filesystem::path settingsPath;
    std::optional<Arrival> arrival;
    std::optional<float> progress;
    std::uint32_t warmFrames = 0; ///< Still to render behind the loading screen.
    float aloneMs = 0.0F; ///< Smoothed time of a frame whose CPU part does not overlap the GPU's.
    bool drainGpu = true; ///< For Device::waitForInput().
    bool playing = false;
    bool turnsWithMouse = false; ///< Playing takes the pointer: an action reads its motion.
    bool takesPointer = false;   ///< As last asked of the window.
    bool keepPipelines = false;
    bool pipelinesReady = false;
};

[[nodiscard]] Result<std::unique_ptr<Host>> openHost(const RunOptions& options);
[[nodiscard]] Result<void> openSwapchain(Host& host, std::string_view name);
void savePipelines(Host& host);

} // namespace kagami::player

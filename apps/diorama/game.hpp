// SPDX-License-Identifier: Apache-2.0
#pragma once

// The diorama without its command line: what a development build, a shipped one and the self-test
// share.

#include "input_track.hpp"
#include "loading_screen.hpp"
#include "sound.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/platform/directories.hpp>
#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/render_2d/glyph_atlas.hpp>
#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/ui_runtime.hpp>
#include <kagami/runtime/world.hpp>

#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace kagami::diorama {

inline constexpr std::string_view kApplicationId = KAGAMI_DIORAMA_ID;
/// For LevelLoader::update() without a window, where nobody waits.
inline constexpr double kLoadAtOnce = std::numeric_limits<double>::infinity();

struct Setup {
    std::filesystem::path assets; ///< Output of kagami_cook.
    std::string shaders;
    std::filesystem::path hrtf;
    /// Without them, nothing is kept.
    std::optional<platform::UserDirectories> user;
    std::string input; ///< A file of recorded input that replaces the devices.
    bool window = true;
    bool hdr = false;
    rhi::ValidationMode validation = rhi::ValidationMode::Off;
    std::string locale = "en";
    renderer::QualityTier quality = renderer::QualityTier::High;
    std::optional<float> scale; ///< Fixes the render scale.
};

/// Members in the order that destruction needs reversed.
struct Game {
    std::unique_ptr<JobSystem> jobs;
    std::unique_ptr<platform::Window> window; ///< Null without Setup::window.
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<renderer::Renderer> renderer;
    std::unique_ptr<runtime::AssetLibrary> assets;
    std::unique_ptr<runtime::SimulationLibrary> library;
    std::unique_ptr<runtime::UiFonts> fonts;
    std::unique_ptr<render_2d::GlyphAtlas> glyphs;
    std::unique_ptr<render_2d::QuadBatcher> quads;
    std::unique_ptr<runtime::World> world;
    std::unique_ptr<runtime::FrameBuilder> builder;
    std::unique_ptr<runtime::ActionMapper> mapper;
    std::unique_ptr<runtime::UiRuntime> ui;
    std::optional<InputTrack> track;
    std::uint64_t trackTick = 0;
    app::LevelLoader levels;
    renderer::QualityTier quality = renderer::QualityTier::High;
    renderer::Upscaling upscaling;
    // Of the window.
    rhi::SwapchainHandle swapchain;
    std::unique_ptr<app::LoadingScreen> loading;
    std::optional<float> progress; ///< Of the loading screen while it shows.
    std::unique_ptr<app::Sound> sound;
    std::unique_ptr<platform::Gamepads> gamepads;
    std::optional<runtime::SavedState> saved;
    bool keepPipelines = false;
    bool pipelinesReady = false;
    bool chinese = false;
};

/// Opens everything and asks for the first level.
[[nodiscard]] Result<std::unique_ptr<Game>> open(const Setup& setup);
/// Runs the window until it closes.
[[nodiscard]] Result<void> play(Game& game);

/// The input of the next tick, which ends at `tickEndNs`.
void applyInput(Game& game, std::uint64_t tickEndNs);
/// The UI over the frame, from the state of the world after its last tick.
[[nodiscard]] Result<renderer::OverlayRecorder> buildUi(Game& game, platform::Extent extent,
                                                        double scale);
/// Renders the world and the UI to `target`, between beginFrame() and present().
[[nodiscard]] Result<void> renderWorld(Game& game, renderer::FrameTarget target, double scale,
                                       std::uint64_t sinceLastFrame);
/// Keeps the pipelines for the next start.
void savePipelines(Game& game);

} // namespace kagami::diorama

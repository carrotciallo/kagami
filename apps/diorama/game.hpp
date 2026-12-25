// SPDX-License-Identifier: Apache-2.0
#pragma once

// The diorama without its command line: what a development build, a shipped one and the self-test
// share.

#include "input_track.hpp"
#include "loading_screen.hpp"
#include "menu.hpp"
#include "physics_tick.hpp"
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
#include <kagami/runtime/settings.hpp>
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
    /// Without them, nothing is kept. Recorded input leaves the saved games alone.
    std::optional<platform::UserDirectories> user;
    std::string input; ///< A file of recorded input that replaces the devices.
    bool window = true;
    bool windowed = false; ///< No fullscreen in this run, whatever the settings say.
    rhi::ValidationMode validation = rhi::ValidationMode::Off;
    runtime::Settings settings;
};

/// The settings of the user.
[[nodiscard]] std::filesystem::path settingsFile(const platform::UserDirectories& user);

/// What a level that the application asked for is for.
struct Arrival {
    bool play = false; ///< Otherwise the level is behind the title.
    std::optional<runtime::SaveFile> save;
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
    std::unique_ptr<runtime::UiRuntime> ui; ///< Of the game. It hides behind the menu.
    std::unique_ptr<Menu> menu;             ///< Has the settings that the player wants.
    std::optional<InputTrack> track;
    std::uint64_t trackTick = 0;
    app::LevelLoader levels;
    runtime::Settings applied; ///< What the window, the renderer and the sound have.
    std::optional<Arrival> arrival;
    app::PhysicsStop physicsStop;
    bool playing = false; ///< There is a game to save.
    double seconds = 0.0; ///< Played.
    // Of the window.
    std::filesystem::path settingsFile; ///< Empty: they are not kept.
    runtime::Settings kept;             ///< What the file has.
    rhi::SwapchainHandle swapchain;
    std::unique_ptr<app::LoadingScreen> loading;
    std::optional<float> progress; ///< Of the loading screen while it shows.
    std::unique_ptr<app::Sound> sound;
    std::unique_ptr<platform::Gamepads> gamepads;
    std::string lastBindingError; ///< Logged once.
    bool keepPipelines = false;
    bool pipelinesReady = false;
};

/// Opens everything and asks for the first level: behind the title in a window without recorded
/// input, else to be played.
[[nodiscard]] Result<std::unique_ptr<Game>> open(const Setup& setup);

/// LevelLoader::update() for the game. Returns whether the level changed.
bool updateLevel(Game& game, double budgetSeconds);
/// Asks for the level that a new game starts with.
[[nodiscard]] Result<void> requestStart(Game& game, bool play);
/// The input of the next tick, which ends at `tickEndNs`.
void applyInput(Game& game, std::uint64_t tickEndNs);
/// The menu if it is open, else the UI of the game over the frame, from the state of the world
/// after its last tick.
renderer::OverlayRecorder buildUi(Game& game, platform::Extent extent, double scale);
/// Renders the world and the UI to `target`, between beginFrame() and present().
[[nodiscard]] Result<void> renderWorld(Game& game, renderer::FrameTarget target, double scale,
                                       std::uint64_t sinceLastFrame);
/// Keeps the pipelines for the next start.
void savePipelines(Game& game);

} // namespace kagami::diorama

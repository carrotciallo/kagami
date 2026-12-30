// SPDX-License-Identifier: Apache-2.0
#pragma once

// Reusable gameplay session (RFC 0006 §3.2, §3.6, F9): shared by standalone kagami_player and by
// kagami_editor Play-in-viewport. Boots either from cooked assets or from an in-memory Registry
// snapshot so Stop discards the play world without mutating the edit document.

#include "config.hpp"
#include "input_track.hpp"
#include "loading_screen.hpp"
#include "menu.hpp"
#include "package.hpp"
#include "physics_tick.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/input.hpp>
#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/actions.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/audio_player.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/ui_fonts.hpp>
#include <kagami/runtime/ui_runtime.hpp>
#include <kagami/runtime/world.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::player {

/// Non-derived components of one entity in the play world, ready to apply back to an edit world
/// ("take over entity changed during play", RFC 0006 §3.2).
struct EntitySnapshot {
    runtime::Entity entity;
    std::vector<runtime::ComponentEdit> components;
};

class PlaySession {
public:
    /// Boots an isolated play world from an in-memory Registry snapshot (editor Play-in-viewport
    /// or programmatic CPU tests). `scene` is copied by value; the caller's Registry is untouched.
    struct RegistryBoot {
        exporter::GameDescription game;
        runtime::Registry scene;
        JobSystem* jobs = nullptr;
        runtime::SimulationLibrary* library = nullptr;
        const runtime::AssetLibrary* assets = nullptr; ///< Optional: for HUD/menu UI loading.
        const runtime::UiFonts* fonts = nullptr;       ///< Optional: required if loading UI.
        render_2d::QuadBatcher* quads = nullptr;       ///< Optional: required to render UI.
        runtime::AudioPlayer* audio = nullptr;         ///< Optional.
        bool enableJournaling = false;
        bool paused = false;
    };

    /// Boots a play world from cooked assets and `game` (standalone kagami_player or headless
    /// cooked-scene runs).
    struct AssetBoot {
        exporter::GameDescription game;
        const runtime::AssetLibrary* assets = nullptr; ///< Required.
        JobSystem* jobs = nullptr;
        runtime::SimulationLibrary* library = nullptr; ///< Required for cooked scenes.
        const runtime::UiFonts* fonts = nullptr;       ///< Optional.
        render_2d::QuadBatcher* quads = nullptr;       ///< Optional.
        runtime::AudioPlayer* audio = nullptr;         ///< Optional.
        /// Optional menu setup. If `document` is empty, loads the UI document named `game.menu`.
        std::optional<Menu::Desc> menu;
        /// True applies `LoadLevel` immediately (headless runs); false queues it in LevelLoader.
        bool loadStartImmediately = false;
        bool enableJournaling = false;
        bool paused = false;
    };

    [[nodiscard]] static Result<std::unique_ptr<PlaySession>> fromRegistry(RegistryBoot boot);
    [[nodiscard]] static Result<std::unique_ptr<PlaySession>> fromAssets(AssetBoot boot);

    PlaySession(const PlaySession&) = delete;
    PlaySession& operator=(const PlaySession&) = delete;
    PlaySession(PlaySession&&) = delete;
    PlaySession& operator=(PlaySession&&) = delete;
    ~PlaySession() = default;

    /// Replaces device input with a recorded track.
    void setInputTrack(const InputTrack& track) {
        track_ = track;
        trackTick_ = 0;
    }

    /// Pause / step / resume controls.
    void setPaused(bool paused) noexcept;
    void pause() noexcept { setPaused(true); }
    void resume() noexcept { setPaused(false); }
    [[nodiscard]] bool paused() const noexcept { return paused_; }
    [[nodiscard]] bool physicsStopped() const noexcept { return physicsStop_.stopped(); }
    void resetPhysicsStop() noexcept { physicsStop_.reset(); }

    /// Deterministic single-tick step (works even while paused). Applies `state`, ticks the world
    /// once, and checks for physics overflow.
    [[nodiscard]] Result<void> stepTick(const runtime::ActionState& state);
    /// Steps one tick using the input track (if attached) or sampling the ActionMapper.
    [[nodiscard]] Result<void> stepOne();
    /// Real-time fixed-step advance. Returns true once when a physics error halts the simulation.
    [[nodiscard]] bool advance(std::uint64_t nowNs, std::uint64_t elapsedNs);

    /// Routes window/gamepad events through menu (when open), HUD and ActionMapper.
    void pushEvent(const platform::WindowEvent& event, bool loading = false);
    void pushEvent(const platform::GamepadEvent& event, bool loading = false);

    /// Requests an explicit level transition through the frame-budgeted LevelLoader.
    void requestLevel(runtime::LoadLevel level) { levels_.request(std::move(level)); }
    /// Frame-budgeted asset preload and level switch. Returns true when the level changed.
    bool updateLevel(runtime::AssetLibrary& assets, renderer::Renderer& renderer,
                     runtime::FrameBuilder& builder, double budgetSeconds);
    [[nodiscard]] std::optional<float> loadingProgress() const noexcept {
        return levels_.progress();
    }

    /// Builds the 3D frame description with the game's bloom/vignette and updates audio if
    /// attached.
    [[nodiscard]] Result<renderer::FrameDesc> buildFrame(runtime::FrameBuilder& builder,
                                                         runtime::AssetLibrary& assets,
                                                         renderer::Renderer& renderer,
                                                         std::uint64_t sinceLastFrameNs = 0);
    /// Syncs and records the active UI overlay (menu if open, else HUD) into the attached batcher.
    /// None: the game shows no UI now.
    [[nodiscard]] std::optional<renderer::OverlayRecorder> buildUi(platform::Extent extent,
                                                                   double scale);

    /// Script errors recorded by the play world (oldest first, up to World::kMaxScriptErrors).
    [[nodiscard]] std::span<const runtime::ScriptError> scriptErrors() const noexcept {
        return world_.scriptErrors();
    }
    /// Returns script errors added since the previous call to takeNewScriptErrors().
    [[nodiscard]] std::vector<runtime::ScriptError> takeNewScriptErrors();
    /// Runs the scripts as the library has them now. Returns how many changed.
    [[nodiscard]] Result<std::size_t> reloadScripts();

    /// Extracts all non-derived components of `entity` in the play world for takeover into an edit
    /// world (RFC 0006 §3.2).
    [[nodiscard]] Result<EntitySnapshot> extractEntitySnapshot(runtime::Entity entity) const;

    void setLocale(std::string_view locale);

    [[nodiscard]] const exporter::GameDescription& game() const noexcept { return game_; }
    [[nodiscard]] runtime::World& world() noexcept { return world_; }
    [[nodiscard]] const runtime::World& world() const noexcept { return world_; }
    [[nodiscard]] runtime::ActionMapper& mapper() noexcept { return mapper_; }
    [[nodiscard]] const runtime::ActionMapper& mapper() const noexcept { return mapper_; }
    [[nodiscard]] runtime::UiRuntime* hud() noexcept { return hud_ ? &*hud_ : nullptr; }
    [[nodiscard]] Menu* menu() noexcept { return menu_.get(); }
    [[nodiscard]] const InputTrack* track() const noexcept { return track_ ? &*track_ : nullptr; }
    [[nodiscard]] double playSeconds() const noexcept { return playSeconds_; }
    void setPlaySeconds(double seconds) noexcept { playSeconds_ = seconds; }

private:
    template <typename Event>
    void route(const Event& event, bool loading);
    PlaySession(exporter::GameDescription game, runtime::World world, runtime::ActionMap actions,
                render_2d::QuadBatcher* quads, runtime::AudioPlayer* audio);

    [[nodiscard]] Result<void> loadUi(const runtime::AssetLibrary& assets,
                                      const runtime::UiFonts& fonts,
                                      std::optional<Menu::Desc> menuDesc);
    void applyInput(std::uint64_t tickEndNs);

    exporter::GameDescription game_;
    runtime::World world_;
    runtime::ActionMapper mapper_;
    render_2d::QuadBatcher* quads_ = nullptr;
    runtime::AudioPlayer* audio_ = nullptr;
    std::optional<runtime::UiRuntime> hud_;
    std::unique_ptr<Menu> menu_;
    std::optional<InputTrack> track_;
    std::uint64_t trackTick_ = 0;
    app::LevelLoader levels_;
    app::PhysicsStop physicsStop_;
    bool paused_ = false;
    double playSeconds_ = 0.0;
    std::uint64_t errorsSince_ = 0; ///< The tick up to which they were taken.
    std::string lastBindingError_;
};

/// Lights about `lightingRows` rows of the frame (GameDescription), twice as many at Ultra,
/// whatever the output's `height`: `frame` has its upscaling and the GI rate of `quality`.
void lightOnGrid(renderer::FrameDesc& frame, renderer::QualityTier quality,
                 std::uint32_t lightingRows, std::uint32_t height);

} // namespace kagami::player

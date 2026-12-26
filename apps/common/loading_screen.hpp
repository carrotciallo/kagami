// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/audio_player.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/world.hpp>

#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

namespace kagami::app {

/// Seconds of loading per frame behind the loading screen.
inline constexpr double kLoadPerFrame = 0.008;
/// Without a window nobody waits.
inline constexpr double kLoadAtOnce = std::numeric_limits<double>::infinity();

/// Changes the level when a script asks for it (docs/gameplay.md §5): the world stands still while
/// the assets load.
class LevelLoader {
public:
    /// Loads `level` next, as if a script had asked for it.
    void request(runtime::LoadLevel level) { request_ = std::move(level); }
    /// What holds assets of a level.
    struct Holders {
        // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members): arguments of one call.
        runtime::World& world;
        runtime::AssetLibrary& assets;
        renderer::Renderer& renderer;
        runtime::FrameBuilder& builder;
        // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
        runtime::AudioPlayer* player = nullptr;
    };
    /// Frame boundary, after the ticks. Releases what the next level does not need, then loads for
    /// `budgetSeconds` per call. A level that cannot be loaded is logged, and the world goes on.
    /// Returns whether the level changed.
    bool update(const Holders& holders, double budgetSeconds);
    /// Of the level being loaded, in [0, 1].
    [[nodiscard]] std::optional<float> progress() const noexcept { return progress_; }

private:
    [[nodiscard]] static Result<void> release(const Holders& holders,
                                              const runtime::LoadLevel& level);
    [[nodiscard]] static Result<runtime::LoadProgress>
    load(const Holders& holders, const runtime::LoadLevel& level, double budgetSeconds);

    std::optional<runtime::LoadLevel> request_;
    std::optional<float> progress_;
    bool wasPaused_ = false;
};

/// A progress bar on black.
class LoadingScreen {
public:
    [[nodiscard]] static Result<std::unique_ptr<LoadingScreen>> create(rhi::Device& device,
                                                                       std::string_view shaders);
    /// Draw a frame without a 3D scene with the returned recorder.
    [[nodiscard]] renderer::OverlayRecorder build(float progress, platform::Extent extent);

private:
    explicit LoadingScreen(std::unique_ptr<render_2d::QuadBatcher> quads)
        : quads_(std::move(quads)) {}

    std::unique_ptr<render_2d::QuadBatcher> quads_;
};

} // namespace kagami::app

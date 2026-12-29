// SPDX-License-Identifier: Apache-2.0
#pragma once

// The play world (RFC 0006 §3.2, §3.6): a copy of the scene that runs in the viewport with the
// levels, scripts, interface, sound and input of the game, and is thrown away on Stop.

#include "actions.hpp"
#include "play_session.hpp"
#include "sound.hpp"

#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/process.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/render_2d/glyph_atlas.hpp>
#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/ui_fonts.hpp>
#include <kagami/runtime/ui_runtime.hpp>
#include <kagami/runtime/world.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace kagami::editor {

struct Editor;

/// What draws the interface of the game. All null without fonts.
struct GameInterface {
    std::unique_ptr<runtime::UiFonts> fonts;
    std::unique_ptr<render_2d::GlyphAtlas> glyphs;
    std::unique_ptr<render_2d::QuadBatcher> quads;
};

struct Play {
    GameInterface ui;
    std::unique_ptr<app::Sound> sound;            ///< Null without a device.
    std::unique_ptr<platform::Gamepads> gamepads; ///< The same.
    std::unique_ptr<player::PlaySession> session; ///< Uses all of the above.
    Guid scene;                                   ///< That it began with.
    std::uint64_t last = 0;                       ///< Time of the last advance.
    std::uint64_t shown = 0;                      ///< Time when the panels last followed it.
    std::string failed;                           ///< What a script said last.
    renderer::CameraDesc camera;                  ///< Of its last frame.
    /// The keys go to the game, and so do the buttons of the mouse over the scene.
    bool focused = true;
    Guid sequence;            ///< The one that plays alone, in place of the game; else null.
    runtime::Entity director; ///< That plays it.
    bool interface = false;   ///< Its interface is in `ui`, for the frame that comes.
};

/// The interface of the document panel over the scene.
struct UiPreview {
    GameInterface with;
    runtime::ActionMap actions;
    std::optional<runtime::UiRuntime> ui; ///< Of the last text without a problem.
    /// What the last picture shows.
    struct Shown {
        std::string text;
        std::string locale;
        std::string part;
        platform::Extent extent;
        [[nodiscard]] bool operator==(const Shown&) const = default;
    } shown;
};

/// Whether the play world runs, and is not paused.
[[nodiscard]] bool playing(const Editor& e);
/// The play world, or else the edit world.
[[nodiscard]] runtime::World& shownWorld(Editor& e);

void perform(Editor& e, const PlayAction& action);
/// A sound that plays by itself, in a world of its own.
struct Audition {
    Guid asset;
    runtime::World world;
    std::unique_ptr<app::Sound> sound;
    std::string state;       ///< Of music: the one that was chosen last.
    std::uint64_t last = 0;  ///< Time of the last tick.
    std::uint64_t heard = 0; ///< Time when something was last audible.
};

/// The game file of the project; without one, what every game has.
[[nodiscard]] Result<exporter::GameDescription> readGame(const Editor& e);
/// `fonts` names a font set.
[[nodiscard]] Result<GameInterface> loadInterface(Editor& e, std::string_view fonts);
/// Makes a play world of `scene` and shows it. Without `game` it has no interface.
[[nodiscard]] Result<void> startPlay(Editor& e, exporter::GameDescription game,
                                     runtime::Registry scene);
void pausePlay(Editor& e, bool paused);
/// Throws the play world away, if there is one.
void stopPlay(Editor& e);
/// Runs the play world up to `now`, and hears the program of the game.
void followPlay(Editor& e, std::uint64_t now);

// rehearsal.cpp

/// Plays the sequence of the document panel in the scene.
void perform(Editor& e, const Rehearse& request);
/// Shows the time of that sequence, or the state of an animation graph, in the document panel.
void showInPanel(Editor& e);
/// The document has changed.
void rehearseAgain(Editor& e);

// ui_preview.cpp

/// Shows the interface that the user edits, unless the game runs.
void followInterface(Editor& e);

// audition.cpp

void perform(Editor& e, const Listen& request);
/// Goes on with the sound that plays, or ends it when it is over.
void followAudition(Editor& e, std::uint64_t now);

// play.cpp

/// True if the game took the event.
[[nodiscard]] bool routePlay(Editor& e, const platform::WindowEvent& event);
/// The frame of the play world. `sinceLast`: nanoseconds.
[[nodiscard]] Result<renderer::FrameDesc> buildPlayFrame(Editor& e, std::uint64_t sinceLast);

} // namespace kagami::editor

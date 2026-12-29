// SPDX-License-Identifier: Apache-2.0
#pragma once

// What the panels ask of the owner of the document.

#include "entity_edits.hpp"
#include "inspector.hpp"
#include "project.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/runtime/ecs.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace kagami::editor {

/// An edit of the groups or the prefab instances: makes the text of the scene anew, with the
/// functions of prefab_edits.hpp.
struct TextEdit {
    EditInfo info;
    std::function<Result<std::string>(const std::string& scene)> change;
};
/// Of the selected entities.
struct EntityAction {
    enum class Kind : std::uint8_t { Duplicate, Copy, Cut, Remove } kind = Kind::Copy;
    std::vector<runtime::Entity> entities;
};
struct Create {
    NewEntity kind = NewEntity::Empty;
};
struct Paste {}; ///< The answer of the window comes to route().
struct PasteText {
    std::string text;
};
/// The scene camera goes to where the view is.
struct PlaceCamera {};
struct Undo {};
struct Redo {};
struct Save {
    bool overwrite = false; ///< What another program wrote.
    bool leave = false;     ///< Afterwards, as Leave does. Saves all that would be lost.
    bool document = false;  ///< That of the document panel, and not the scene.
};
struct Quit {};
/// Goes on with what asked about the changes that are not saved, which are lost.
struct Leave {};
/// What is at this pixel of the scene? The answer comes to Shell::showPicked().
struct Pick {
    std::array<std::uint32_t, 2> pixel{};
    bool extend = false; ///< Add it to the selection, or take it out.
    /// Puts this asset there, or onto the entity, in place of an answer.
    std::optional<Guid> place;
};
/// Of the project.
struct AssetAction {
    enum class Kind : std::uint8_t {
        Open, ///< A scene in the viewport, others in the document panel or another program.
        Place,
        Settings, ///< Its meta.
        FindUses,
        Replace, ///< Its uses, with another one that the user chooses.
        FindMissing,
        OpenOutside,
        NewMaterial,
        Game ///< The settings of the project, which are no asset.
    } kind = Kind::Open;
    Guid asset;
};
/// Everything that names `from` names `to`.
struct ReplaceAsset {
    Guid from;
    Guid to;
};
struct NewMaterial {
    std::string name;
};
/// In another program, at a line if there is one.
struct OpenFile {
    std::filesystem::path file;
    std::uint32_t line = 0;
};
/// The tool gives the selection back as it was before the drag.
struct CancelDrag {
    std::uint64_t group = 0;
};
/// The camera shows all of the entities.
struct FrameEntities {
    std::vector<runtime::Entity> entities;
};
/// A new prefab of the selection, which an instance replaces.
struct MakePrefab {
    std::vector<runtime::Entity> entities;
    std::string name;
};
/// Writes the overrides of an instance into its prefab.
struct ApplyOverrides {
    std::uint64_t instance = 0;
};
/// Opens another scene of the project, or the scene of a prefab.
struct OpenScene {
    Guid scene;
};
struct OpenProject {
    std::filesystem::path path; ///< Of its directory or its `*.game.json`.
};
struct NewProject {
    ProjectTemplate kind = ProjectTemplate::Empty;
    std::filesystem::path directory; ///< Its last part is the title.
};
struct NewScene {
    std::string name;
};
/// Copies files into the project; a single model goes into the scene, in front of the view.
struct Import {
    std::vector<std::filesystem::path> files;
};
/// What to do about the changes that a crash left.
struct Recover {
    bool restore = false;
};
/// Of the play world (RFC 0006 §3.6).
struct PlayAction {
    enum class Kind : std::uint8_t {
        Toggle, ///< Starts, pauses or goes on.
        Step,   ///< One tick.
        Stop,
        TakeOver, ///< `entities` become in the document what they are now.
        Program   ///< The own program of the game: starts it, or ends it.
    } kind = Kind::Toggle;
    std::vector<runtime::Entity> entities;
};
/// A change of the document that the document panel shows.
struct DocumentEdit {
    EditInfo info;
    std::function<Result<std::string>(const std::string& text)> change;
    std::optional<std::string> select; ///< The place to show then.
};
/// Of the documents of the document panel; all but Show concern the one that it shows.
struct DocumentAction {
    enum class Kind : std::uint8_t { Show, Undo, Redo, Close } kind = Kind::Show;
    std::size_t index = 0; ///< To show.
};
/// Shows the scene at a time of the sequence in the document panel.
struct Rehearse {
    double time = 0.0;
    bool run = false; ///< Goes on from there.
};
/// Plays the sound, cue or music of the document panel as it was saved.
struct Listen {
    bool play = false; ///< Else it stops.
};
/// Writes the packages of the game into a directory.
struct MakePackages {
    std::filesystem::path out;
};
/// What an agent may do in this session.
enum class AgentAccess : std::uint8_t { Asked, Look, Edit, Files, Refused };
struct AgentAction {
    std::uint64_t agent = 0;
    std::optional<AgentAccess> access; ///< None: it is disconnected.
};
struct CopyText {
    std::string text;
};
/// What the user wants of the owner of the document.
using Action =
    std::variant<SceneEdit, TextEdit, EntityAction, Create, Paste, PasteText, PlaceCamera, Undo,
                 Redo, Save, Quit, Leave, Pick, CancelDrag, FrameEntities, MakePrefab,
                 ApplyOverrides, OpenScene, OpenProject, NewProject, NewScene, Import, Recover,
                 AssetAction, ReplaceAsset, NewMaterial, OpenFile, PlayAction, DocumentEdit,
                 DocumentAction, Rehearse, Listen, AgentAction, CopyText, MakePackages>;

} // namespace kagami::editor

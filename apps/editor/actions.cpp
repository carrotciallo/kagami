// SPDX-License-Identifier: Apache-2.0
// The one way from what the user does to the document and the edit world.
#include "editor.hpp"
#include "prefab_edits.hpp"

#include <kagami/platform/system.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::editor {
namespace {

using widgets::Toasts;

template <typename T, typename... Of>
constexpr bool kOneOf = (std::is_same_v<T, Of> || ...);

/// Undoes the last edit or, with `again`, makes it again.
void travel(Editor& e, bool again) {
    SceneDocument& document = e.file->document();
    if (!(again ? document.canRedo() : document.canUndo())) {
        return; // It was possible when the user asked for more than there is.
    }
    const std::string text =
        (again ? e.shell->say("Redone: ", "已重做：") : e.shell->say("Undone: ", "已撤销：")) +
        std::string(again ? document.redoName() : document.undoName());
    const std::map<std::uint64_t, runtime::Entity, std::less<>> before = document.ids().entities;
    const auto done = again ? document.redo(e.world) : document.undo(e.world);
    followed(e, done);
    if (done) {
        e.shell->reload();
        std::vector<runtime::Entity> back;
        for (const auto& [id, entity] : document.ids().entities) {
            if (!before.contains(id)) {
                back.push_back(entity);
            }
        }
        if (!back.empty()) {
            e.shell->select(std::move(back));
        }
        e.shell->tell(text, widgets::Toasts::Tone::Info);
    }
}

/// What a Save is about.
struct ToSave {
    bool scene = false;
    std::vector<SourceDocument*> documents;
};
[[nodiscard]] ToSave toSave(Editor& e, const Save& request) {
    ToSave out;
    const bool all = request.leave && !request.document &&
                     !(e.leaving && std::holds_alternative<Guid>(*e.leaving));
    const bool one = request.document ||
                     (e.leaving && std::holds_alternative<Editor::ClosedDocument>(*e.leaving));
    if (one) {
        if (SourceDocument* open = e.documents.shown()) {
            out.documents.push_back(open);
        }
        return out;
    }
    out.scene = e.file && (request.leave ? e.file->document().modified() : !e.play);
    for (SourceDocument& open : e.documents.all) {
        if (all && open.document().modified()) {
            out.documents.push_back(&open);
        }
    }
    return out;
}

void save(Editor& e, const Save& request) {
    const ToSave what = toSave(e, request);
    const bool written = (what.scene && e.file->changedOutside()) ||
                         std::ranges::any_of(what.documents, &SourceDocument::changedOutside);
    if (written && !request.overwrite) {
        e.shell->askOverwrite(request);
        return;
    }
    Result<void> result;
    for (SourceDocument* open : what.documents) {
        result = result.and_then([&] { return open->save(); });
    }
    if (what.scene && result) {
        result = e.file->save();
        if (result) {
            saved(e);
        }
    }
    e.shell->documents().reload();
    if (!result) {
        refuse(e, result.error());
        return;
    }
    e.shell->tell(e.shell->say("Saved", "已保存"), Toasts::Tone::Good);
    if (request.leave) {
        leaveNow(e);
    }
}

[[nodiscard]] Result<std::string> readSource(const Editor& e, const Guid& guid) {
    return e.workspace->prefabs()(guid);
}

/// A new prefab of the entities, which an instance replaces.
[[nodiscard]] Result<void> makePrefab(Editor& e, const MakePrefab& request) {
    SceneDocument& document = e.file->document();
    const auto pivot = e.shell->viewport().pivot(request.entities);
    const Vec3d place = pivot ? pivot->position : Vec3d{};
    const auto prefab = createSource(e.workspace->info().root, request.name + ".scene.json",
                                     copyEntities(e.world.registry(), request.entities, place));
    if (!prefab) {
        return std::unexpected(prefab.error());
    }
    e.workspace->refresh();
    const EditInfo info{.name = e.shell->say("Make a prefab", "做成 prefab"), .group = e.joined++};
    return document.apply(e.world, info, {.removed = request.entities})
        .and_then([&] {
            return addPrefabInstance(
                document.text(), {.name = request.name, .prefab = prefab->guid, .position = place});
        })
        .and_then([&](const std::string& text) { return document.applyText(e.world, info, text); });
}

/// Writes the overrides of an instance into the source of its prefab.
[[nodiscard]] Result<void> applyOverrides(Editor& e, std::uint64_t id) {
    SceneDocument& document = e.file->document();
    const auto& instances = document.metadata().prefabs;
    const auto instance = std::ranges::find(instances, id, &runtime::PrefabInstance::id);
    if (instance == instances.end()) {
        return {}; // An action before this one has removed it.
    }
    const SourceAsset* source = e.workspace->find(instance->prefab);
    if (source == nullptr) {
        return makeError(ErrorCode::NotFound, "the prefab has no source file");
    }
    return readSource(e, instance->prefab)
        .and_then([&](const std::string& prefab) {
            return applyPrefabOverridesToSource(prefab, instance->overridesJson);
        })
        .and_then([&](const std::string& text) {
            return platform::writeFileAtomic(source->sourcePath, std::as_bytes(std::span(text)),
                                             platform::Durability::Disk);
        })
        .and_then([&] { return revertPrefabOverride(document.text(), id); })
        .and_then([&](const std::string& text) {
            return document.applyText(
                e.world, {.name = e.shell->say("Apply overrides", "覆盖写回 prefab")}, text);
        })
        .and_then([&] { return document.refreshPrefabs(e.world); });
}

struct Perform {
    Editor* editor;

    void operator()(const SceneEdit& edit) const {
        Editor& e = *editor;
        if (e.play) { // It stays in the play world, which the user may take over.
            if (const auto applied = e.play->session->world().apply(edit.edit); !applied) {
                e.shell->tell(applied.error().message, Toasts::Tone::Danger);
            }
            e.redraw.sceneChanged();
            return;
        }
        const auto applied = e.file->document().apply(e.world, edit.info, edit.edit);
        followed(e, applied);
        if (applied && edit.info.group == 0) {
            e.shell->reload(); // A name or a kind shows in the outliner too.
        }
    }
    void operator()(const EntityAction& action) const {
        Editor& e = *editor;
        const runtime::Registry& scene = e.world.registry();
        // An action before this one may have removed some.
        std::vector<runtime::Entity> entities = action.entities;
        std::erase_if(entities, [&](runtime::Entity entity) { return !scene.alive(entity); });
        if (entities.empty()) {
            return;
        }
        const std::string what = std::format(" ({})", e.shell->nameOf(entities));
        switch (action.kind) {
        case EntityAction::Kind::Duplicate:
            insert(e, e.shell->say("Duplicate", "创建副本") + what,
                   duplicateEntities(scene, entities));
            return;
        case EntityAction::Kind::Copy:
            e.window->setClipboard(copyEntities(scene, entities));
            return;
        case EntityAction::Kind::Cut:
            e.window->setClipboard(copyEntities(scene, entities));
            remove(e.shell->say("Cut", "剪切") + what, std::move(entities));
            return;
        case EntityAction::Kind::Remove:
            remove(e.shell->say("Delete", "删除") + what, std::move(entities));
            return;
        }
    }
    void operator()(const Create& create) const {
        insert(*editor, editor->shell->say("New entity", "新建实体"),
               createEntity(editor->world.registry(), create.kind, newPlace(*editor)));
    }
    void operator()(const Paste& /*paste*/) const { editor->window->requestPaste(); }
    void operator()(const PasteText& paste) const {
        const auto edit = pasteEntities(editor->world.registry(), paste.text);
        if (!edit) {
            editor->shell->tell(
                editor->shell->say("The clipboard holds no entities", "剪贴板里没有实体"),
                Toasts::Tone::Warning);
            return;
        }
        insert(*editor, editor->shell->say("Paste", "粘贴"), *edit);
    }
    void operator()(const PlaceCamera& /*place*/) const {
        const renderer::CameraDesc& view = editor->fly.view();
        runtime::Camera camera = editor->world.registry().resource<runtime::Camera>();
        camera.position = view.position;
        camera.rotation = view.rotation;
        const auto bytes = std::as_bytes(std::span(&camera, 1));
        (*this)(
            SceneEdit{.info = {.name = editor->shell->say("Move the scene camera", "移动场景相机")},
                      .edit = {.resources = {{.resource = runtime::kResourceId<runtime::Camera>,
                                              .value = {bytes.begin(), bytes.end()}}}}});
    }
    void operator()(const Undo& /*undo*/) const { travel(*editor, false); }
    void operator()(const Redo& /*redo*/) const { travel(*editor, true); }
    void operator()(const Save& request) const { save(*editor, request); }
    void operator()(const Quit& /*quit*/) const { leave(*editor, Editor::Outside{}); }
    void operator()(const Leave& /*leave*/) const { leaveNow(*editor); }
    void operator()(const TextEdit& edit) const {
        Editor& e = *editor;
        SceneDocument& document = e.file->document();
        const auto applied = edit.change(document.text()).and_then([&](const std::string& text) {
            return document.applyText(e.world, edit.info, text);
        });
        followed(e, applied);
        if (applied && edit.info.group == 0) {
            e.shell->reload();
        }
    }
    void operator()(const Pick& pick) const { editor->pick = pick; }
    void operator()(const CancelDrag& cancel) const {
        Editor& e = *editor;
        SceneDocument& document = e.file->document();
        if (document.canUndo() && document.undoGroup() == cancel.group) {
            followed(e, document.undo(e.world));
            e.shell->reload();
        }
    }
    void operator()(const FrameEntities& frame) const {
        if (const auto sphere = editor->shell->viewport().sphereOf(frame.entities)) {
            editor->fly.frame(sphere->center, sphere->radius);
        }
    }
    void operator()(const MakePrefab& request) const {
        followed(*editor, makePrefab(*editor, request));
        editor->shell->reload();
    }
    void operator()(const ApplyOverrides& request) const {
        followed(*editor, applyOverrides(*editor, request.instance));
        editor->shell->reload();
    }
    void operator()(const OpenScene& open) const { leave(*editor, open.scene); }
    void operator()(const OpenProject& open) const { leave(*editor, open.path); }
    void operator()(const NewProject& project) const { createProject(*editor, project); }
    void operator()(const NewScene& scene) const { createScene(*editor, scene); }
    void operator()(const Import& files) const { importFiles(*editor, files); }
    void operator()(const AssetAction& action) const { perform(*editor, action); }
    void operator()(const ReplaceAsset& request) const { perform(*editor, request); }
    void operator()(const NewMaterial& request) const { perform(*editor, request); }
    void operator()(const OpenFile& request) const { perform(*editor, request); }
    void operator()(const DocumentEdit& edit) const { perform(*editor, edit); }
    void operator()(const DocumentAction& action) const { perform(*editor, action); }
    void operator()(const Rehearse& request) const { perform(*editor, request); }
    void operator()(const Listen& request) const { perform(*editor, request); }
    void operator()(const AgentAction& action) const { perform(*editor, action); }
    void operator()(const MakePackages& request) const { perform(*editor, request); }
    void operator()(const CopyText& copy) const { editor->window->setClipboard(copy.text); }
    void operator()(const PlayAction& action) const { perform(*editor, action); }
    void operator()(const Recover& answer) const { recover(*editor, answer.restore); }

private:
    void remove(std::string name, std::vector<runtime::Entity> entities) const {
        Editor& e = *editor;
        const auto removed = e.file->document().apply(e.world, {.name = std::move(name)},
                                                      {.removed = std::move(entities)});
        followed(e, removed);
        e.shell->reload();
    }
};

/// If the edit world stays as it is, so that an agent may go on with its own edit.
[[nodiscard]] bool leavesWorld(const Action& action) {
    const auto* pick = std::get_if<Pick>(&action);
    return (pick != nullptr && !pick->place) ||
           std::visit(
               []<typename T>(const T&) {
                   return kOneOf<T, FrameEntities, Save, OpenFile, DocumentEdit, DocumentAction,
                                 Rehearse, Listen, AgentAction, CopyText, MakePackages>;
               },
               action);
}

} // namespace

void followed(Editor& e, const Result<void>& result) {
    if (!result) {
        e.shell->tell(result.error().message, Toasts::Tone::Danger);
        e.shell->reload();
        return;
    }
    e.builder.keepHistory();
    e.redraw.sceneChanged();
    e.unjournaled = platform::monotonicNanoseconds();
}

void insert(Editor& e, std::string name, const runtime::EditScene& edit) {
    std::vector<runtime::Entity> made;
    made.reserve(edit.created);
    for (std::uint32_t i = 0; i < edit.created; ++i) {
        made.push_back(e.world.registry().upcoming(i));
    }
    const auto applied = e.file->document().apply(e.world, {.name = std::move(name)}, edit);
    followed(e, applied);
    if (applied) {
        e.shell->reload();
        e.shell->select(std::move(made));
    }
}

Vec3d newPlace(const Editor& e) {
    constexpr float kDistance = 5.0F;
    const renderer::CameraDesc& view = e.fly.view();
    const Vec3 ahead = rotate(view.rotation, Vec3{0.0F, 0.0F, -kDistance});
    const auto near = [](double value) { return std::round(value * 10.0) / 10.0; };
    return {near(view.position.x + ahead.x), near(view.position.y + ahead.y),
            near(view.position.z + ahead.z)};
}

void applyActions(Editor& e) {
    for (const Action& action : e.shell->takeActions()) {
        // Of the project, and not of a scene.
        const bool outside = std::visit(
            []<typename T>(const T&) {
                return kOneOf<T, Quit, Leave, OpenScene, OpenProject, NewProject, NewScene, Import,
                              AssetAction, ReplaceAsset, NewMaterial, OpenFile, DocumentEdit,
                              DocumentAction, Save, AgentAction, CopyText, MakePackages>;
            },
            action);
        // While the game runs, nothing changes the document but what is taken over.
        const bool played = std::visit(
            []<typename T>(const T&) {
                return kOneOf<T, SceneEdit, Pick, FrameEntities, PlayAction, Rehearse>;
            },
            action);
        if (outside || (e.file && (!e.play || played))) {
            if (!leavesWorld(action) && interruptAgents(e) &&
                std::holds_alternative<Undo>(action)) {
                continue; // That was the last edit.
            }
            std::visit(Perform{&e}, action);
        }
    }
    if (e.shell->editsDocument()) {
        const SourceDocument* open = e.documents.shown();
        e.shell->show(open == nullptr ? DocumentState{}
                                      : DocumentState{.canUndo = open->document().canUndo(),
                                                      .canRedo = open->document().canRedo(),
                                                      .modified = open->document().modified()});
        return;
    }
    if (!e.file || e.play) {
        e.shell->show({});
        return;
    }
    const SceneDocument& document = e.file->document();
    e.shell->show({.canUndo = document.canUndo(),
                   .canRedo = document.canRedo(),
                   .modified = document.modified()});
}

} // namespace kagami::editor

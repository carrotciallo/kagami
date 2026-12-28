// SPDX-License-Identifier: Apache-2.0
// The one way from what the user does to the document and the edit world.
#include "editor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::editor {
namespace {

using widgets::Toasts;

/// The world has followed the document, or refused to.
void followed(Editor& e, const Result<void>& result) {
    if (!result) {
        e.shell->tell(result.error().message, widgets::Toasts::Tone::Danger);
        e.shell->reload();
        return;
    }
    e.builder.keepHistory();
    e.redraw.sceneChanged();
}

/// Undoes the last edit or, with `again`, makes it again.
void travel(Editor& e, bool again) {
    SceneDocument& document = e.file.document();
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

void save(Editor& e, const Save& request) {
    if (!request.overwrite && e.file.changedOutside()) {
        e.shell->askOverwrite(request);
        return;
    }
    if (const auto saved = e.file.save(); !saved) {
        e.shell->tell(saved.error().message, widgets::Toasts::Tone::Danger);
        return;
    }
    e.quit = e.quit || request.quit;
    e.shell->tell(e.shell->say("Saved", "已保存"), widgets::Toasts::Tone::Good);
}

/// Applies an edit that makes entities, and selects them.
void insert(Editor& e, std::string name, const runtime::EditScene& edit) {
    std::vector<runtime::Entity> made;
    made.reserve(edit.created);
    for (std::uint32_t i = 0; i < edit.created; ++i) {
        made.push_back(e.world.registry().upcoming(i));
    }
    const auto applied = e.file.document().apply(e.world, {.name = std::move(name)}, edit);
    followed(e, applied);
    if (applied) {
        e.shell->reload();
        e.shell->select(std::move(made));
    }
}

/// In front of the view, on a place with short numbers.
[[nodiscard]] Vec3d newPlace(const Editor& e) {
    constexpr float kDistance = 5.0F;
    const renderer::CameraDesc& view = e.fly.view();
    const Vec3 ahead = rotate(view.rotation, Vec3{0.0F, 0.0F, -kDistance});
    const auto near = [](double value) { return std::round(value * 10.0) / 10.0; };
    return {near(view.position.x + ahead.x), near(view.position.y + ahead.y),
            near(view.position.z + ahead.z)};
}

struct Perform {
    Editor* editor;

    void operator()(const SceneEdit& edit) const {
        Editor& e = *editor;
        const auto applied = e.file.document().apply(e.world, edit.info, edit.edit);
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
    void operator()(const Quit& request) const {
        if (request.discard) {
            editor->quit = true;
        } else {
            quit(*editor);
        }
    }

private:
    void remove(std::string name, std::vector<runtime::Entity> entities) const {
        Editor& e = *editor;
        const auto removed = e.file.document().apply(e.world, {.name = std::move(name)},
                                                     {.removed = std::move(entities)});
        followed(e, removed);
        e.shell->reload();
    }
};

} // namespace

void quit(Editor& e) {
    if (e.file.document().modified()) {
        e.shell->askQuit();
    } else {
        e.quit = true;
    }
}

void applyActions(Editor& e) {
    for (const Action& action : e.shell->takeActions()) {
        std::visit(Perform{&e}, action);
    }
    const SceneDocument& document = e.file.document();
    e.shell->show({.canUndo = document.canUndo(),
                   .canRedo = document.canRedo(),
                   .modified = document.modified()});
}

} // namespace kagami::editor

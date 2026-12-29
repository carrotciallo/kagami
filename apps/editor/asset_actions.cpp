// SPDX-License-Identifier: Apache-2.0
// What the user does with the sources of the project.
#include "asset_browser.hpp"
#include "editor.hpp"
#include "prefab_edits.hpp"

#include <kagami/platform/process.hpp>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::editor {
namespace {

using Tone = widgets::Toasts::Tone;

/// Of the file, without the endings of its kind.
[[nodiscard]] std::string nameOf(const SourceAsset& asset) {
    const std::string file = std::filesystem::path(asset.relativePath).filename().string();
    return file.substr(0, file.find('.'));
}

/// The component that names assets of this kind, if entities have one.
[[nodiscard]] std::optional<std::uint32_t> componentFor(std::string_view kind) {
    if (kind == "model" || kind == "procmesh") {
        return runtime::kComponentId<runtime::Model>;
    }
    if (kind == "material") {
        return runtime::kComponentId<runtime::MaterialOverride>;
    }
    if (kind == "script") {
        return runtime::kComponentId<runtime::Script>;
    }
    if (kind == "sound" || kind == "sound_cue") {
        return runtime::kComponentId<runtime::AudioSource>;
    }
    if (kind == "animgraph") {
        return runtime::kComponentId<runtime::AnimationGraph>;
    }
    if (kind == "sequence") {
        return runtime::kComponentId<runtime::Sequence>;
    }
    return std::nullopt;
}

/// A change of one component, whose value `change` makes from the one that the entity has.
template <typename T, typename F>
[[nodiscard]] runtime::ComponentEdit changed(const runtime::Registry& scene, runtime::Entity entity,
                                             const F& change) {
    const T* old = scene.get<T>(entity);
    T value = old == nullptr ? T{} : *old;
    change(value);
    const auto bytes = std::as_bytes(std::span(&value, 1));
    return {.entity = entity,
            .component = runtime::kComponentId<T>,
            .value = {bytes.begin(), bytes.end()}};
}

/// The asset goes to `entity`, which may name another one of its kind.
void give(Editor& e, const SourceAsset& asset, std::uint32_t component, runtime::Entity entity) {
    const runtime::Registry& scene = e.world.registry();
    runtime::EditScene edit;
    if (component == runtime::kComponentId<runtime::MaterialOverride>) {
        edit.components.push_back(changed<runtime::MaterialOverride>(
            scene, entity, [&](auto& value) { value.material = asset.guid; }));
    } else if (scene.component(entity, component) == nullptr) {
        edit = addComponent(scene, std::span(&entity, 1), component, asset.guid);
    } else {
        e.shell->tell(
            e.shell->say("The entity has one already; its field in the inspector names it",
                         "实体已经有这种组件，可以在检查器里换"),
            Tone::Warning);
        return;
    }
    const auto applied = e.file->document().apply(
        e.world, {.name = e.shell->say("Assign ", "指定 ") + nameOf(asset)}, edit);
    followed(e, applied);
    if (applied) {
        e.shell->reload();
        e.shell->select({entity});
    }
}

void placePrefab(Editor& e, const SourceAsset& asset, const Vec3d& position) {
    SceneDocument& document = e.file->document();
    const auto applied =
        addPrefabInstance(document.text(),
                          {.name = nameOf(asset), .prefab = asset.guid, .position = position})
            .and_then([&](const std::string& text) {
                return document.applyText(
                    e.world, {.name = e.shell->say("Place a prefab", "放置 prefab")}, text);
            });
    followed(e, applied);
    e.shell->reload();
}

/// The text of a scene knows its own entities; one light of the profile stands for itself.
void placeProfile(Editor& e, const SourceAsset& asset, const Vec3d& position) {
    runtime::EditScene edit = createEntity(e.world.registry(), NewEntity::Spot, position);
    for (runtime::ComponentEdit& value : edit.components) {
        if (value.component == runtime::kComponentId<runtime::Light>) {
            runtime::Light light;
            std::memcpy(&light, value.value.data(), sizeof(light));
            light.ies = asset.guid;
            std::memcpy(value.value.data(), &light, sizeof(light));
        }
    }
    insert(e, e.shell->say("Place a light", "放置灯光"), edit);
}

/// Shows who names what, or that nobody does.
void showUses(Editor& e, std::string title, std::vector<AssetUse> uses) {
    if (uses.empty()) {
        e.shell->tell(title + e.shell->say(": none", "：没有"), Tone::Good);
        return;
    }
    e.shell->assets().showUses(std::move(title), std::move(uses));
}

/// Opens the file in the program that the user has for it.
void openOutside(Editor& e, const std::filesystem::path& file, std::uint32_t line) {
    if (const auto opened = platform::openInExternalEditor(file, line); !opened) {
        refuse(e, opened.error());
    }
}

void open(Editor& e, const SourceAsset& asset) {
    if (asset.kind == "scene") {
        leave(e, asset.guid);
    } else if (documentType(asset.kind) != nullptr) {
        openDocument(e, {.path = asset.sourcePath, .kind = asset.kind, .asset = asset.guid});
    } else {
        openOutside(e, asset.sourcePath, 0);
    }
}

} // namespace

void placeAsset(Editor& e, const SourceAsset& asset, const AssetPlace& place) {
    if (!e.file) {
        return;
    }
    if (e.play) { // The document stays as it is while the game runs.
        e.shell->tell(e.shell->say("Stop the game to place assets", "请先停止试玩再放置资产"),
                      Tone::Warning);
        return;
    }
    interruptAgents(e);
    if (asset.kind == "scene") {
        placePrefab(e, asset, place.position);
        return;
    }
    if (asset.kind == "light_profile") {
        placeProfile(e, asset, place.position);
        return;
    }
    const auto component = componentFor(asset.kind);
    if (!component) {
        e.shell->tell(
            e.shell->say("An asset of this kind has no place in a scene", "这种资产不能放进场景"),
            Tone::Warning);
        return;
    }
    const bool stands = component == runtime::kComponentId<runtime::Model>;
    if (!stands && place.onto != runtime::Entity{}) {
        give(e, asset, *component, place.onto);
        return;
    }
    if (*component == runtime::kComponentId<runtime::MaterialOverride>) {
        e.shell->tell(e.shell->say("Drop a material onto a model", "请把材质拖到模型上"),
                      Tone::Warning);
        return;
    }
    runtime::EditScene edit = createEntity(e.world.registry(), NewEntity::Empty, place.position);
    const runtime::Entity entity = edit.components.front().entity;
    const auto part =
        addComponent(e.world.registry(), std::span(&entity, 1), *component, asset.guid);
    edit.components.insert(edit.components.end(), part.components.begin(), part.components.end());
    insert(e, e.shell->say("Place ", "放置 ") + nameOf(asset), edit);
}

void perform(Editor& e, const AssetAction& action) {
    if (!e.workspace) {
        return;
    }
    const std::filesystem::path& root = e.workspace->info().root;
    if (action.kind == AssetAction::Kind::FindMissing) {
        showUses(e, e.shell->say("References to missing assets", "失效的引用"),
                 findMissingReferences(root));
        return;
    }
    if (action.kind == AssetAction::Kind::Game) {
        openDocument(e, {.path = e.workspace->info().gameFile, .kind = "game"});
        return;
    }
    const SourceAsset* asset = e.workspace->find(action.asset);
    if (asset == nullptr) {
        return; // It is gone since the panel showed it.
    }
    switch (action.kind) {
    case AssetAction::Kind::Open:
        open(e, *asset);
        return;
    case AssetAction::Kind::Place: {
        const auto& selection = e.shell->selection();
        placeAsset(e, *asset,
                   {.position = newPlace(e),
                    .onto = selection.size() == 1 ? selection.front() : runtime::Entity{}});
        return;
    }
    case AssetAction::Kind::Settings:
        openDocument(
            e, {.path = asset->metaPath, .kind = asset->kind, .meta = true, .asset = asset->guid});
        return;
    case AssetAction::Kind::FindUses:
        showUses(e, e.shell->say("Uses of ", "使用者：") + asset->relativePath,
                 findUses(root, asset->guid));
        return;
    case AssetAction::Kind::Replace:
        e.shell->askReplacement(*asset);
        return;
    case AssetAction::Kind::OpenOutside:
        openOutside(e, asset->sourcePath, 0);
        return;
    case AssetAction::Kind::Game:
    case AssetAction::Kind::FindMissing:
    case AssetAction::Kind::NewMaterial: // The shell asks for a name first.
        return;
    }
}

void perform(Editor& e, const ReplaceAsset& request) {
    if (!e.workspace) {
        return;
    }
    if (e.file && e.file->document().modified()) {
        e.shell->tell(e.shell->say("Save the scene first; this changes files",
                                   "请先保存场景，这个操作会直接修改文件"),
                      Tone::Warning);
        return;
    }
    const auto count = replaceGuidReferences(e.workspace->info().root, request.from, request.to);
    if (!count) {
        refuse(e, count.error());
        return;
    }
    e.workspace->refresh();
    e.shell->tell(
        std::format("{}{}", e.shell->say("References replaced: ", "已替换引用："), *count),
        Tone::Good);
}

void perform(Editor& e, const NewMaterial& request) {
    if (!e.workspace) {
        return;
    }
    const auto made = createSource(e.workspace->info().root, request.name + ".material.json",
                                   "{\n    \"baseColor\": [0.8, 0.8, 0.8, 1.0],\n"
                                   "    \"metallic\": 0.0,\n    \"roughness\": 0.5\n}\n");
    if (!made) {
        refuse(e, made.error());
        return;
    }
    e.workspace->refresh();
    open(e, *made);
}

void perform(Editor& e, const OpenFile& request) {
    openOutside(e, request.file, request.line);
}

} // namespace kagami::editor

// SPDX-License-Identifier: Apache-2.0
// The project and the scene that are open, and what outlives a crash.
#include "editor.hpp"

#include <kagami/core/hash.hpp>
#include <kagami/core/log.hpp>

#include <algorithm>
#include <format>
#include <string_view>
#include <utility>

namespace kagami::editor {
namespace {

using Tone = widgets::Toasts::Tone;

/// An edit is in the journal this long after the last one.
constexpr std::uint64_t kJournalDelay = 1'000'000'000;
/// Of a frame, for the assets of a scene that opens.
constexpr double kLoadBudget = 0.05;

[[nodiscard]] bool samePlace(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::error_code error;
    return std::filesystem::equivalent(a, b, error) && !error;
}

[[nodiscard]] std::filesystem::path cookedDirectory(const Editor& e, const ProjectInfo& info) {
    const auto& given = e.options.project;
    if (!e.options.cooked.empty() &&
        (samePlace(given, info.root) || samePlace(given, info.gameFile))) {
        return e.options.cooked;
    }
    if (samePlace(info.root, KAGAMI_EDITOR_SAMPLE)) {
        return KAGAMI_EDITOR_ASSET_DIR; // The build has cooked it already.
    }
    const std::u8string root = info.root.generic_u8string();
    return e.user.cache / "projects" /
           std::format("{:016x}", hash64(std::as_bytes(std::span(root)))) / "cooked";
}

/// Nothing is left to recover.
void dropJournal(Editor& e) {
    e.unjournaled.reset();
    if (!e.journal) {
        return;
    }
    if (const auto cleared = e.journal->clear(); !cleared) {
        logWarn("editor: {}", cleared.error().message);
    }
}

/// The user has given up what is not saved. A question about a recovery that is still open stays.
void giveUp(Editor& e) {
    if (e.unjournaled || (e.file && e.file->document().modified())) {
        dropJournal(e);
    }
}

/// Tells the panels what is there.
void showProject(Editor& e) {
    std::vector<AssetName> assets;
    for (const runtime::cooked::ManifestEntry& entry : e.assets.manifest().entries) {
        assets.push_back({.guid = entry.guid,
                          .type = entry.type,
                          .name = std::string(runtime::Manifest::nameOf(entry))});
    }
    e.shell->setAssets(std::move(assets));
    std::vector<SourceAsset> sources;
    if (e.workspace) {
        sources.assign(e.workspace->sources().begin(), e.workspace->sources().end());
    }
    e.shell->setSources(std::move(sources));

    ProjectState state;
    if (e.workspace) {
        state.title = e.workspace->info().title;
        state.packages = e.workspace->info().root.parent_path() / "packages";
        for (const SourceAsset& source : e.workspace->sources()) {
            constexpr std::string_view kEnding = ".scene.json";
            if (source.relativePath.ends_with(kEnding) && !source.guid.isNull()) {
                state.scenes.push_back({.id = toString(source.guid),
                                        .title = source.relativePath.substr(
                                            0, source.relativePath.size() - kEnding.size()),
                                        .icon = icons::kDocument});
            }
        }
    }
    if (const auto recent = RecentProjects::open(e.options.userDirectory)) {
        state.recent = recent->entries();
    }
    e.shell->showProject(std::move(state));
}

/// The world of a document that was just read.
[[nodiscard]] Result<runtime::World> worldOf(const Editor& e, const SceneDocument& document,
                                             const Guid& scene) {
    runtime::Registry registry = document.scene();
    registry.resource<runtime::Level>().scene = scene; // As loadScene() does it.
    return editWorld(std::move(registry), e.library.get());
}

void enterWorld(Editor& e, runtime::World world) {
    interruptAgents(e);
    e.world = std::move(world);
    e.builder.invalidateHistory();
    e.redraw.sceneChanged();
    showWorld(e);
}

void closeScene(Editor& e) {
    interruptAgents(e);
    stopPlay(e);
    e.opening.reset();
    e.file.reset();
    e.journal.reset();
    e.unjournaled.reset();
    e.changedOutside = false;
    e.metered.reset();
    e.shell->showLight(std::nullopt, 0.0F);
    if (auto world = editWorld({}, nullptr)) {
        e.world = std::move(*world);
    }
    e.builder.invalidateHistory();
    e.redraw.overlayChanged();
    showWorld(e);
}

/// Gives back what the assets of the project hold.
void closeProject(Editor& e) {
    closeAgents(e);
    e.packaging.reset(); // Waits for one that is being written.
    closeScene(e);
    // Reads in flight write into memory of the renderer.
    while (e.assets.streamingReads() > 0 && e.assets.stream(*e.renderer)) {
    }
    e.builder.releaseMaterials(*e.renderer);
    e.assets.unload(*e.renderer, {});
    e.assets = {};
    e.documents = {};
    e.shell->documents().reload();
    e.previewer.reset();
    e.pictured = {};
    e.pictureMissing = false;
    e.library.reset();
    e.workspace.reset();
    e.placing.reset();
    e.startScene.clear();
}

/// Opens the output of the cooker.
[[nodiscard]] Result<void> connect(Editor& e) {
    auto assets = runtime::AssetLibrary::open(e.workspace->cooked());
    if (!assets) {
        return std::unexpected(assets.error());
    }
    if (auto enabled = assets->enableStreaming(); !enabled) {
        return enabled;
    }
    auto library = runtime::SimulationLibrary::open(e.workspace->cooked());
    if (!library) {
        return std::unexpected(library.error());
    }
    e.assets = std::move(*assets);
    e.library = std::make_unique<runtime::SimulationLibrary>(std::move(*library));
    return {};
}

[[nodiscard]] Result<void> enterScene(Editor& e, const Guid& scene) {
    const SourceAsset* source = e.workspace->find(scene);
    if (source == nullptr) {
        return makeError(ErrorCode::NotFound, "the scene has no source file");
    }
    auto file = SceneFile::open(source->sourcePath, e.workspace->prefabs());
    if (!file) {
        return std::unexpected(file.error());
    }
    auto world = worldOf(e, file->document(), scene);
    if (!world) {
        return std::unexpected(world.error());
    }
    giveUp(e);
    closeScene(e);
    e.file = std::make_unique<SceneFile>(std::move(*file));
    enterWorld(e, std::move(*world));
    const std::vector<runtime::Entity> all{e.world.registry().entities().begin(),
                                           e.world.registry().entities().end()};
    if (const auto reached = e.assets.reach(scene, e.world.registry(), all)) {
        e.builder.releaseMaterials(*e.renderer);
        e.assets.unload(*e.renderer, *reached);
    }
    auto journal = EditJournal::open(e.file->path(), e.options.userDirectory);
    if (!journal) {
        logWarn("editor: changes would not outlive a crash: {}", journal.error().message);
        return {};
    }
    e.journal = std::move(*journal);
    if (const auto left = e.journal->recoverLatest()) {
        if (left->sceneText != e.file->document().text()) {
            e.shell->askRecover(left->name);
        } else {
            dropJournal(e);
        }
    }
    return {};
}

/// Loads the assets of the scene that is being opened while the frames go on.
void loadScene(Editor& e) {
    if (!e.opening || !e.pipelinesReady) {
        return;
    }
    const Guid scene = e.opening->scene;
    const auto progress = e.assets.preload(*e.renderer, scene, kLoadBudget);
    if (progress && !progress->done()) {
        return;
    }
    if (e.shell->asking()) {
        return; // The answer may be about this scene, or end the editor.
    }
    const std::optional<std::string> givenUp = std::move(e.opening->givenUp);
    e.opening.reset();
    if (!progress) {
        refuse(e, progress.error());
    } else if (e.file && e.file->document().modified() && givenUp != e.file->document().text()) {
        leave(e, scene); // The user has gone on with the scene that is open.
    } else if (const auto entered = enterScene(e, scene); !entered) {
        refuse(e, entered.error());
    }
}

/// The file of the scene is another one than the editor wrote.
void followFile(Editor& e) {
    if (e.play) {
        return; // Afterwards; the next cook asks again.
    }
    if (!e.file || !e.file->changedOutside()) {
        e.changedOutside = false;
        return;
    }
    if (e.file->document().modified()) {
        if (!std::exchange(e.changedOutside, true)) {
            e.shell->tell(e.shell->say("Another program has changed the file of this scene",
                                       "另一个程序修改了这个场景的文件"),
                          Tone::Warning);
        }
        return;
    }
    auto file = SceneFile::open(e.file->path(), e.workspace->prefabs());
    if (!file) {
        return; // It may be half written, or gone; saving asks then.
    }
    auto world = worldOf(e, file->document(), e.world.registry().resource<runtime::Level>().scene);
    if (!world) {
        refuse(e, world.error());
        closeScene(e);
        return;
    }
    e.file = std::make_unique<SceneFile>(std::move(*file));
    enterWorld(e, std::move(*world));
}

void followAssets(Editor& e) {
    const auto reloaded = e.assets.reload(*e.renderer);
    if (!reloaded) {
        refuse(e, reloaded.error());
    } else if (*reloaded != 0) {
        e.builder.invalidateHistory();
    }
    if (const auto simulated = e.library->reload(); !simulated) {
        refuse(e, simulated.error());
    }
    if (e.play) {
        const auto scripts = e.play->session->reloadScripts();
        if (!scripts) {
            refuse(e, scripts.error());
        } else if (*scripts != 0) {
            e.shell->tell(e.shell->say("The game runs the new scripts", "试玩已换用新脚本"),
                          widgets::Toasts::Tone::Good);
        }
    }
    if (e.file && !e.file->document().metadata().prefabs.empty()) {
        interruptAgents(e);
        if (const auto made = e.file->document().refreshPrefabs(e.world); !made) {
            refuse(e, made.error());
        }
        e.shell->reload();
    }
    e.redraw.sceneChanged();
}

void takeCook(Editor& e, const CookSummary& cook) {
    if (cook.fatalError) {
        refuse(e, *cook.fatalError);
        return;
    }
    for (const cooker::CookFailure& failure : cook.stats.failures) {
        e.log->add({.level = LogLevel::Error,
                    .source = "cook",
                    .text = failure.message,
                    .file = failure.meta});
    }
    if (!cook.stats.failures.empty()) {
        e.shell->tell(std::format("{}: {}", cook.stats.failures.front().meta,
                                  cook.stats.failures.front().message),
                      Tone::Danger);
    }
    if (e.library == nullptr) {
        if (const auto connected = connect(e); !connected) {
            refuse(e, connected.error());
        }
    } else if (cook.manifestUpdated) {
        followAssets(e);
    }
    showProject(e);
    followFile(e);
    followDocuments(e);
    openStartScene(e);
    placeImported(e);
    const bool waits = e.play && e.placing && e.assets.manifest().find(*e.placing) != nullptr;
    if (!e.workspace->cooking() && !waits) {
        e.placing.reset(); // It cannot be cooked, which was said above.
    }
}

/// Writes the changes where a crash leaves them.
void keepJournal(Editor& e, std::uint64_t now) {
    if (!e.unjournaled || !e.journal || now - *e.unjournaled < kJournalDelay ||
        e.shell->viewport().dragging()) {
        return;
    }
    e.unjournaled.reset();
    const SceneDocument& document = e.file->document();
    if (!document.modified()) {
        dropJournal(e);
        return;
    }
    if (const auto kept = e.journal->append(document.canUndo() ? document.undoName() : "", "user",
                                            document.text());
        !kept) {
        logWarn("editor: {}", kept.error().message);
    }
}

void go(Editor& e, const Editor::Destination& to) {
    if (const auto* scene = std::get_if<Guid>(&to)) {
        const bool unsaved = e.file && e.file->document().modified();
        e.opening = {.scene = *scene,
                     .givenUp = unsaved ? std::optional(e.file->document().text()) : std::nullopt};
    } else if (const auto* project = std::get_if<std::filesystem::path>(&to)) {
        openProject(e, *project);
    } else if (std::holds_alternative<Editor::ClosedDocument>(to)) {
        closeDocument(e);
    } else {
        e.quit = true;
    }
}

} // namespace

std::filesystem::path firstProject(const Options& options) {
    if (!options.project.empty()) {
        return options.project;
    }
    const auto recent = RecentProjects::open(options.userDirectory);
    const bool any = recent && !recent->entries().empty();
    return any ? recent->entries().front() : std::filesystem::path(KAGAMI_EDITOR_SAMPLE);
}

LogQueue::LogQueue() {
    setLogListener({.context = this, .hear = [](void* self, LogLevel level, std::string_view text) {
                        static_cast<LogQueue*>(self)->add(
                            {.level = level, .text = std::string(text)});
                    }});
}

LogQueue::~LogQueue() {
    setLogListener({});
}

void LogQueue::add(ConsolePanel::Line line) {
    const std::scoped_lock lock(mutex_);
    lines_.push_back(std::move(line));
}

std::vector<ConsolePanel::Line> LogQueue::take() {
    const std::scoped_lock lock(mutex_);
    return std::exchange(lines_, {});
}

Result<runtime::World> editWorld(runtime::Registry scene, runtime::SimulationLibrary* library) {
    return runtime::World::create(std::move(scene), nullptr, library)
        .transform([](runtime::World world) {
            world.setPaused(true);
            return world;
        });
}

void refuse(Editor& e, const Error& error) {
    logError("editor: {}", error.message);
    e.shell->tell(error.message, Tone::Danger);
}

void leave(Editor& e, Editor::Destination to) {
    const bool scene = e.file && e.file->document().modified();
    bool lost = scene; // Other scenes leave the documents open.
    if (std::holds_alternative<Editor::ClosedDocument>(to)) {
        const SourceDocument* open = e.documents.shown();
        lost = open != nullptr && open->document().modified();
    } else if (!std::holds_alternative<Guid>(to)) {
        lost = scene || e.documents.modified();
    }
    if (lost) {
        e.leaving = std::move(to);
        e.shell->askLeave();
    } else {
        go(e, to);
    }
}

void leaveNow(Editor& e) {
    if (!e.leaving) {
        return;
    }
    const Editor::Destination to = std::move(*e.leaving);
    e.leaving.reset();
    if (std::holds_alternative<Editor::Outside>(to)) {
        giveUp(e); // For a scene or a project, that waits until it can open.
    }
    go(e, to);
}

void showWorld(Editor& e) {
    if (!e.file) {
        e.shell->setScene(e.world.registry(), nullptr,
                          e.workspace ? e.workspace->info().title
                                      : e.shell->say("No project", "没有项目"));
        return;
    }
    const std::string name = e.file->path().filename().string();
    e.shell->setScene(e.world.registry(), &e.file->document(), name.substr(0, name.find('.')));
}

void openStartScene(Editor& e) {
    if (e.startScene.empty() || e.library == nullptr) {
        return;
    }
    const auto* entry = e.assets.manifest().findByName(e.startScene);
    if (entry == nullptr && e.workspace->cooking()) {
        return; // The cook that ended may have begun before the scene was written.
    }
    const std::string name = std::exchange(e.startScene, {});
    if (entry != nullptr && entry->type == runtime::cooked::AssetType::Scene) {
        e.opening = {.scene = entry->guid, .givenUp = {}};
    } else {
        e.shell->tell(std::format("{}: {}", name,
                                  e.shell->say("there is no such scene, or it cannot be cooked",
                                               "没有这个场景，或者它无法 cook")),
                      Tone::Danger);
    }
}

void openProject(Editor& e, const std::filesystem::path& path) {
    auto info = openProject(path);
    if (!info) {
        refuse(e, info.error());
        return;
    }
    auto workspace = Workspace::open({.info = *info,
                                      .cooked = cookedDirectory(e, *info),
                                      .searchPaths = e.options.searchPaths,
                                      .jobs = e.jobs.get()});
    if (!workspace) {
        refuse(e, workspace.error());
        return;
    }
    giveUp(e);
    closeProject(e);
    e.workspace = std::move(*workspace);
    openAgents(e);
    e.startScene = info->startScene;
    if (e.workspace->hasOutput()) {
        if (const auto connected = connect(e); !connected) {
            logWarn("editor: {}: {}", e.workspace->cooked().string(), connected.error().message);
        }
        openStartScene(e);
    } else {
        e.shell->tell(e.shell->say("Cooking the assets…", "正在 cook 资产…"), Tone::Info);
    }
    if (auto recent = RecentProjects::open(e.options.userDirectory)) {
        recent->add(info->gameFile.empty() ? info->root : info->gameFile);
        if (const auto kept = recent->save(); !kept) {
            logWarn("editor: {}", kept.error().message);
        }
    }
    showWorld(e);
    showProject(e);
}

void createProject(Editor& e, const NewProject& project) {
    const auto made =
        createProject(project.directory, project.directory.filename().string(), project.kind);
    if (!made) {
        refuse(e, made.error());
        return;
    }
    leave(e, made->gameFile);
}

void createScene(Editor& e, const NewScene& scene) {
    if (!e.workspace) {
        return;
    }
    const auto made = createScene(e.workspace->info().root, scene.name, ProjectTemplate::LitRoom);
    if (!made) {
        refuse(e, made.error());
        return;
    }
    e.workspace->refresh();
    e.shell->tell(made->relativePath, Tone::Good);
    showProject(e);
    if (!e.file || !e.file->document().modified()) {
        e.startScene = std::filesystem::path(scene.name).filename().string();
    }
}

void importFiles(Editor& e, const Import& request) {
    if (!e.workspace) {
        return;
    }
    std::vector<SourceAsset> imported;
    for (const std::filesystem::path& file : request.files) {
        auto asset = importFile(e.workspace->info().root, file);
        if (asset) {
            imported.push_back(std::move(*asset));
        } else {
            refuse(e, asset.error());
        }
    }
    if (imported.empty()) {
        return;
    }
    if (imported.size() == 1 && imported.front().kind == "model") {
        e.placing = imported.front().guid;
    }
    e.workspace->refresh();
    e.shell->tell(e.shell->say("Imported: ", "已导入：") + imported.front().relativePath +
                      (imported.size() > 1 ? std::format(" +{}", imported.size() - 1) : ""),
                  Tone::Good);
}

void placeImported(Editor& e) {
    if (!e.placing || !e.file || e.play || e.assets.manifest().find(*e.placing) == nullptr) {
        return;
    }
    if (const SourceAsset* asset = e.workspace->find(*e.placing)) {
        placeAsset(e, *asset, {.position = newPlace(e)});
    }
    e.placing.reset();
}

void followSession(Editor& e, std::uint64_t now) {
    for (ConsolePanel::Line& line : e.log->take()) {
        e.shell->console().add(std::move(line));
    }
    if (e.workspace) {
        if (const auto cook = e.workspace->poll(now)) {
            takeCook(e, *cook);
        }
    }
    loadScene(e);
    keepJournal(e, now);
}

void recover(Editor& e, bool restore) {
    if (!e.journal || !e.file) {
        return;
    }
    if (!restore) {
        dropJournal(e);
        return;
    }
    const Guid scene = e.world.registry().resource<runtime::Level>().scene;
    const auto restored =
        e.journal->recoverLatest()
            .and_then([&](JournalEntry left) { return e.file->restore(std::move(left.sceneText)); })
            .and_then([&] { return worldOf(e, e.file->document(), scene); })
            .transform([&](runtime::World world) { enterWorld(e, std::move(world)); });
    if (!restored) {
        refuse(e, restored.error());
    }
}

void saved(Editor& e) {
    e.changedOutside = false;
    dropJournal(e);
}

} // namespace kagami::editor

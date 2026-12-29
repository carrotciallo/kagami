// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "fly_camera.hpp"
#include "journal.hpp"
#include "packager.hpp"
#include "play.hpp"
#include "preview.hpp"
#include "redraw.hpp"
#include "scene_file.hpp"
#include "shell.hpp"
#include "source_document.hpp"
#include "ui_overlay.hpp"
#include "workspace.hpp"

#include <kagami/agent_mcp/local_server.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/platform/directories.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace kagami::editor {

struct Options {
    std::filesystem::path project; ///< Empty: the last one, or else the sample.
    std::string cooked;            ///< Of `project`; empty: in the cache of the user.
    std::string scene;             ///< Empty: the one that the game starts with.
    std::string shaders = KAGAMI_SHADER_DIR;
    std::vector<std::filesystem::path> searchPaths{KAGAMI_EDITOR_SEARCH_DIR};
    std::string userDirectory;
    /// Where the players for packages are, by platform.
    std::vector<std::filesystem::path> players{KAGAMI_PLAYER_KITS, KAGAMI_WINDOWS_PLAYER_KITS};
    rhi::ValidationMode validation = rhi::ValidationMode::Off;
    bool hdr = false;
    bool agent = false; ///< Joins an editor in place of being one.
};

/// The edit world, which never ticks (RFC 0006 §3.2).
[[nodiscard]] Result<runtime::World> editWorld(runtime::Registry scene,
                                               runtime::SimulationLibrary* library);

/// Messages of all threads on their way to the console.
class LogQueue {
public:
    LogQueue();
    ~LogQueue();
    LogQueue(const LogQueue&) = delete;
    LogQueue& operator=(const LogQueue&) = delete;
    LogQueue(LogQueue&&) = delete;
    LogQueue& operator=(LogQueue&&) = delete;

    void add(ConsolePanel::Line line);
    [[nodiscard]] std::vector<ConsolePanel::Line> take();

private:
    std::mutex mutex_;
    std::vector<ConsolePanel::Line> lines_;
};

/// Those that are connected to the open project.
struct Agents {
    agent_mcp::LocalMcpServer server;
    std::set<std::uint64_t> announced; ///< The user has heard of them.
    bool edited = false;               ///< Since the panels showed the world.
};

/// Packages that are asked for, and then written in the background.
struct Packaging {
    std::filesystem::path out;
    std::future<std::vector<Result<Package>>> done; ///< Not valid until the cooker is idle.
};

struct Editor {
    Options options;
    std::unique_ptr<LogQueue> log = std::make_unique<LogQueue>();
    platform::UserDirectories user;
    // The device builds its pipelines with the jobs, and its swapchain refers to the window.
    std::unique_ptr<JobSystem> jobs;
    std::unique_ptr<platform::Window> window;
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<renderer::Renderer> renderer;
    std::unique_ptr<Workspace> workspace; ///< Null: no project is open.
    runtime::AssetLibrary assets;
    /// `world` points to it. Null until the project has cooked output.
    std::unique_ptr<runtime::SimulationLibrary> library;
    std::unique_ptr<SceneFile> file; ///< Null: `world` is empty.
    std::optional<EditJournal> journal;
    OpenDocuments documents; ///< Of the document panel.
    runtime::World world;    ///< Follows the document of `file`.
    runtime::FrameBuilder builder;
    rhi::SwapchainHandle swapchain;
    std::unique_ptr<app::UiOverlay> ui;
    std::unique_ptr<Shell> shell;
    std::unique_ptr<Play> play; ///< While the game runs in the viewport.
    std::unique_ptr<UiPreview> uiPreview;
    std::unique_ptr<Audition> audition;
    std::optional<Packaging> packaging;
    std::unique_ptr<Agents> agents; ///< Null: no project is open, or it has another editor.
    platform::ChildProcess program; ///< The game as a program of its own.
    std::string programText;        ///< What it wrote after the last end of a line.
    app::FlyCamera fly;
    Redraw redraw;

    /// Where the user goes once the document is saved or given up.
    struct Outside {};
    struct ClosedDocument {}; ///< The document of the document panel is closed.
    using Destination =
        std::variant<Outside, Guid, std::filesystem::path, ClosedDocument>; ///< A scene, a project.
    std::optional<Destination> leaving; ///< While a question about it is open.
    std::string startScene;             ///< By its name, once the project is cooked.
    /// The scene whose assets load, while the one before it is still open.
    struct Opening {
        Guid scene;
        /// The text of the open document if the user has given it up. A later edit asks again.
        std::optional<std::string> givenUp;
    };
    std::optional<Opening> opening;
    std::optional<std::uint64_t> unjournaled; ///< Time of the last edit that is not in `journal`.
    std::optional<Guid> placing; ///< An imported model that goes into the scene once it is cooked.
    std::optional<Pick> pick;    ///< For the next frame of the scene.
    std::unique_ptr<Previewer> previewer; ///< Of the project, once a picture was needed.
    /// The asset whose picture the assets panel shows, as it was cooked.
    struct Pictured {
        Guid asset;
        std::optional<Hash128> content; ///< Null: it is not cooked.
        std::optional<Hash128> edited;  ///< Of the text of a material that is not saved.
        [[nodiscard]] bool operator==(const Pictured&) const = default;
    } pictured;
    bool pictureMissing = false;                    ///< It has to be rendered.
    std::uint64_t joined = std::uint64_t{1} << 40U; ///< The group of edits that belong together.
    bool changedOutside = false;                    ///< The user knows that the file has changed.

    std::string savedPanels;
    float exposure = 0.0F; ///< Of the last frame, as the shell has it.
    float split = 0.5F;    ///< The same: where the reference begins.
    /// The pixel whose light the meter shows; none: it is to be measured.
    std::optional<std::array<std::uint32_t, 2>> metered;
    ViewSettings::Look look; ///< The same.
    std::uint64_t lastUpdate = 0;
    std::uint64_t lastDrawn = 0;
    std::optional<std::uint64_t> resized; ///< When the scene got its size, while it is coarse.
    bool pipelinesReady = false;
    bool focused = true;
    bool quit = false;
};

// agents.cpp

/// Lets agents join the project that was opened.
void openAgents(Editor& e);
void closeAgents(Editor& e);
/// Does what they ask, between two frames.
void followAgents(Editor& e);
/// Before anything else changes the edit world: undoes what an agent has not finished.
/// True if there was something.
bool interruptAgents(Editor& e);
void perform(Editor& e, const AgentAction& action);
/// Connects the standard streams to the editor that has the project open, as the MCP server of a
/// client, until they close.
[[nodiscard]] Result<void> joinEditor(const Options& options);

// packages.cpp

void perform(Editor& e, const MakePackages& request);
/// Writes the packages once everything is cooked, and tells the user where they are.
void followPackages(Editor& e);

// session.cpp: what is open.

/// Of the options, the last one or the sample.
[[nodiscard]] std::filesystem::path firstProject(const Options& options);

/// Goes there, after a question if something is not saved.
void leave(Editor& e, Editor::Destination to);
/// Goes where a question was about, without another one.
void leaveNow(Editor& e);
void openProject(Editor& e, const std::filesystem::path& path);
/// Opens Editor::startScene, once the project has it.
void openStartScene(Editor& e);
/// Shows the edit world, or that there is none.
void showWorld(Editor& e);
void createProject(Editor& e, const NewProject& project);
void createScene(Editor& e, const NewScene& scene);
void importFiles(Editor& e, const Import& request);
/// Puts Editor::placing into the scene, unless it is not cooked yet or the game runs.
void placeImported(Editor& e);
/// Loads a scene that is being opened, takes what the cooker has made, and keeps the journal.
void followSession(Editor& e, std::uint64_t now);
/// Answers Shell::askRecover().
void recover(Editor& e, bool restore);
/// After the document is saved.
void saved(Editor& e);

/// Tells the user why something did not work.
void refuse(Editor& e, const Error& error);

// asset_pictures.cpp

/// Shows the picture of the asset that the user has selected. While the viewport is `idle`, renders
/// one that is not there yet.
void followPicture(Editor& e, bool idle);

// frame.cpp: the picture.

[[nodiscard]] Result<void> routeEvents(Editor& e);
/// Draws a frame if something changed; else waits a little.
[[nodiscard]] Result<void> drawFrame(Editor& e, std::uint64_t now);

// actions.cpp

/// The world has followed the document, or refused to.
void followed(Editor& e, const Result<void>& result);
/// Applies an edit that makes entities, and selects them.
void insert(Editor& e, std::string name, const runtime::EditScene& edit);
/// In front of the view, on a place with short numbers.
[[nodiscard]] Vec3d newPlace(const Editor& e);

// asset_actions.cpp

/// Where an asset goes that the user puts into the scene.
struct AssetPlace {
    Vec3d position;
    runtime::Entity onto; ///< What is there, for assets that belong to an entity.
};
/// Adds an entity or an instance of a prefab, or gives the asset to the entity that is there.
void placeAsset(Editor& e, const SourceAsset& asset, const AssetPlace& place);
void perform(Editor& e, const AssetAction& action);
void perform(Editor& e, const ReplaceAsset& request);
void perform(Editor& e, const NewMaterial& request);
void perform(Editor& e, const OpenFile& request);

// documents.cpp

/// Shows a document, which may be open already.
void openDocument(Editor& e, const DocumentSource& source);
/// The one that shows, without a question.
void closeDocument(Editor& e);
void perform(Editor& e, const DocumentEdit& edit);
void perform(Editor& e, const DocumentAction& action);
/// Files may have changed, or their assets were cooked.
void followDocuments(Editor& e);
/// Of a `*.material.json`.
[[nodiscard]] Result<runtime::CookedMaterial> parseMaterial(const std::string& text);

/// Does what the user asked the shell for.
void applyActions(Editor& e);

} // namespace kagami::editor

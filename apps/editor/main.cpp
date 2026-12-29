// SPDX-License-Identifier: Apache-2.0
// The editor (RFC 0006, docs/ui.md §6.7): panels docked around a scene, which is drawn only when
// something changes. Edits go to its source file.
//
//   kagami_editor [--project PATH] [--scene NAME] [--cooked DIR] [--search-path DIR]... [--hdr]
//                 [--validation off|core|sync|gpuav] [--shaders DIR] [--user-dir DIR]
//                 [--players DIR]
//   kagami_editor --agent [--project PATH] [--user-dir DIR]
//
// --project names a directory of assets or a *.game.json (default: the last project, or else
// assets/diorama), and --scene the scene to open in place of the first one. The editor cooks the
// assets in the background into --cooked, by default a directory in the cache of the user. Files
// that a meta names may lie in a --search-path (default: assets/fonts). The editor keeps its own
// files in the directories of the platform, or below --user-dir. Packages take the player from the
// directories linux and windows in --players (default: those of the ship and msvc-ship presets).
//
// --agent opens no window: it is the MCP server that a client starts (docs/mcp.md), and joins the
// editor that has the project open. The user decides there what the agent may do.
#include "arguments.hpp"
#include "editor.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <cstddef>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace kagami; // NOLINT(google-build-using-namespace): application entry point.
using editor::Editor;
using editor::Options;

[[nodiscard]] Result<Options> parseOptions(std::span<const char* const> args) {
    Options options;
    std::string project;
    const std::map<std::string_view, std::string*> texts{{"--project", &project},
                                                         {"--scene", &options.scene},
                                                         {"--cooked", &options.cooked},
                                                         {"--shaders", &options.shaders},
                                                         {"--user-dir", &options.userDirectory}};
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view name = args[i];
        if (name == "--hdr" || name == "--agent") {
            (name == "--hdr" ? options.hdr : options.agent) = true;
            continue;
        }
        const auto text = texts.find(name);
        const bool known = text != texts.end() || name == "--validation" ||
                           name == "--search-path" || name == "--players";
        if (!known || i + 1 == args.size()) {
            return makeError(ErrorCode::InvalidArgument,
                             std::string(known ? "missing value for " : "unknown option ") +
                                 std::string(name));
        }
        const std::string_view value = args[++i];
        if (text != texts.end()) {
            *text->second = value;
            continue;
        }
        if (name == "--search-path") {
            options.searchPaths.emplace_back(value);
            continue;
        }
        if (name == "--players") {
            options.players = {value};
            continue;
        }
        const auto mode = app::parseValidation(value);
        if (!mode) {
            return makeError(ErrorCode::InvalidArgument, "bad value for --validation");
        }
        options.validation = *mode;
    }
    options.project = project;
    return options;
}

[[nodiscard]] Result<std::unique_ptr<Editor>> start(const Options& options) {
    auto user = platform::userDirectories("dev.kagami.editor", options.userDirectory);
    if (!user) {
        return std::unexpected(user.error());
    }
    auto jobs = JobSystem::create({});
    if (!jobs) {
        return std::unexpected(jobs.error());
    }
    auto device = rhi::Device::create({.applicationName = "kagami_editor",
                                       .validation = options.validation,
                                       .presentation = true,
                                       .jobs = jobs->get()});
    if (!device) {
        return std::unexpected(device.error());
    }
    auto renderer = renderer::Renderer::create(**device, {.shaderDirectory = options.shaders});
    if (!renderer) {
        return std::unexpected(renderer.error());
    }
    auto builder = runtime::FrameBuilder::create(**renderer);
    if (!builder) {
        return std::unexpected(builder.error());
    }
    auto world = editor::editWorld({}, nullptr);
    if (!world) {
        return std::unexpected(world.error());
    }
    return std::make_unique<Editor>(Editor{.options = options,
                                           .user = std::move(*user),
                                           .jobs = std::move(*jobs),
                                           .device = std::move(*device),
                                           .renderer = std::move(*renderer),
                                           .world = std::move(*world),
                                           .builder = std::move(*builder)});
}

[[nodiscard]] std::filesystem::path panelFile(const Editor& e) {
    return e.user.config / "panels.txt";
}

/// The panels as the last run left them; without a file, or with a broken one, where they start.
void restorePanels(Editor& e) {
    const std::filesystem::path file = panelFile(e);
    std::error_code error;
    if (std::filesystem::exists(file, error)) {
        const auto bytes = platform::readFile(file);
        const auto restored = bytes.and_then([&](const std::vector<std::byte>& data) {
            std::string text(data.size(), '\0');
            std::ranges::transform(data, text.begin(),
                                   [](std::byte b) { return std::to_integer<char>(b); });
            return e.shell->setPanels(text);
        });
        if (!restored) {
            logWarn("editor: {}: {}", file.string(), restored.error().message);
        }
    }
    e.savedPanels = e.shell->panelText();
}

void savePanels(Editor& e) {
    std::string text = e.shell->panelText();
    if (text == e.savedPanels) {
        return;
    }
    if (auto written = platform::writeFileAtomic(panelFile(e), std::as_bytes(std::span(text)));
        !written) {
        logWarn("editor: {}: {}", panelFile(e).string(), written.error().message);
    }
    e.savedPanels = std::move(text); // One warning for each layout is enough.
}

[[nodiscard]] Result<void> openWindow(Editor& e) {
    const Options& options = e.options;
    auto window = platform::Window::create(
        {.title = "Kagami Editor", .appId = "dev.kagami.editor", .width = 1600, .height = 900});
    if (!window) {
        return std::unexpected(window.error());
    }
    e.window = std::move(*window);
    auto swapchain = e.device->createSwapchain(
        {.window = e.window->nativeHandle(),
         .extent = e.window->framebufferExtent(),
         .preferredEncoding = options.hdr ? rhi::DisplayEncoding::Hdr10 : rhi::DisplayEncoding::Sdr,
         .debugName = "editor"});
    if (!swapchain) {
        return std::unexpected(swapchain.error());
    }
    e.swapchain = *swapchain;
    if (options.hdr &&
        e.device->swapchainInfo(e.swapchain).encoding != rhi::DisplayEncoding::Hdr10) {
        logWarn("HDR10 unavailable on this surface; presenting SDR");
    }
    auto ui = app::UiOverlay::create(*e.jobs, *e.device, options.shaders, KAGAMI_TOOL_FONT,
                                     KAGAMI_NUMBER_FONT);
    if (!ui) {
        return std::unexpected(ui.error());
    }
    e.ui = std::move(*ui);
    e.shell = std::make_unique<editor::Shell>(
        e.world.registry(), "", e.ui->fonts(), e.ui->chain(), e.ui->numbers(),
        platform::userLocale().starts_with("zh") ? editor::Language::Chinese
                                                 : editor::Language::English);
    e.shell->documents().setDocuments(e.documents);
    e.shell->viewport().setBoxes(
        [&e](const Guid& model) -> std::optional<editor::ModelBox> {
            const auto index = e.assets.find(model);
            if (!index) {
                return std::nullopt;
            }
            const runtime::Asset& asset = e.assets.at(*index);
            return editor::ModelBox{.min = asset.boundsMin, .max = asset.boundsMax};
        },
        [&e](const Guid& collider) -> std::optional<editor::ModelBox> {
            const auto* found = e.library ? e.library->findCollider(collider) : nullptr;
            if (found == nullptr) {
                return std::nullopt;
            }
            return editor::ModelBox{.min = found->boundsMin(), .max = found->boundsMax()};
        });
    restorePanels(e);
    // KagamiCheckStrip.cmake looks for the first line.
    logInfo("editor: F4 changes between the work view and the full view");
    logInfo("editor: hold right mouse over the scene to look, W/A/S/D/Q/E move, Shift faster, "
            "wheel adjusts EV100, R returns to the scene camera");
    return {};
}

void openFirstProject(Editor& e) {
    editor::openProject(e, editor::firstProject(e.options));
    if (!e.options.scene.empty()) {
        e.opening.reset();
        e.startScene = e.options.scene;
        editor::openStartScene(e);
    }
}

[[nodiscard]] Result<void> run(const Options& options) {
    auto opened = start(options);
    if (!opened) {
        return std::unexpected(opened.error());
    }
    Editor& e = **opened;
    if (auto ready = openWindow(e); !ready) {
        return ready;
    }
    openFirstProject(e);
    while (!e.quit) {
        if (auto routed = editor::routeEvents(e); !routed) {
            return routed;
        }
        editor::applyActions(e);
        editor::followAgents(e);
        const std::uint64_t now = platform::monotonicNanoseconds();
        editor::followSession(e, now);
        editor::followPackages(e);
        editor::followPlay(e, now);
        editor::showInPanel(e);
        editor::followInterface(e);
        editor::followAudition(e, now);
        if (auto drawn = editor::drawFrame(e, now); !drawn) {
            return drawn;
        }
        savePanels(e);
    }
    savePanels(e);
    return e.device->waitIdle();
}

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): only std::bad_alloc can escape, which terminates.
int main(int argc, char** argv) {
    const auto options =
        parseOptions(std::span<const char* const>(argv, static_cast<std::size_t>(argc)));
    if (!options) {
        kagami::logError("{}", options.error().message);
        return 2;
    }
    if (auto result = options->agent ? editor::joinEditor(*options) : run(*options); !result) {
        kagami::logError("{}", result.error().message);
        return 1;
    }
    return 0;
}

// SPDX-License-Identifier: Apache-2.0
// The editor (RFC 0006, docs/ui.md §6.7): panels docked around a cooked scene, which is drawn only
// when something changes. Edits go to its source file.
//
//   kagami_editor [--assets DIR] [--scene NAME] [--hdr] [--validation off|core|sync|gpuav]
//                 [--shaders DIR] [--user-dir DIR]
//
// --assets names a kagami_cook output (default: that of assets/diorama, made by the
// kagami_diorama_assets target) and --scene a scene in it (default "garden"), whose source file
// opens. A new cook changes the models in the open scene. The editor keeps its files in the
// directories of the platform, or below --user-dir.
#include "arguments.hpp"
#include "cooker.hpp"
#include "editor.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/directories.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace kagami; // NOLINT(google-build-using-namespace): application entry point.
using editor::Editor;

constexpr auto kIdleWait = std::chrono::milliseconds(4);
constexpr std::uint64_t kSecond = 1'000'000'000;
/// Between the frames of a window without the focus.
constexpr std::uint64_t kBackgroundInterval = kSecond / 15;
/// The scene stays coarse for this long after its size changed, as it does with each step of a
/// drag.
constexpr std::uint64_t kCoarseTime = kSecond / 5;
/// A smaller scene is not drawn.
constexpr std::uint32_t kLeastPixels = 16;

struct Options {
    std::string assets = KAGAMI_EDITOR_ASSET_DIR;
    std::string shaders = KAGAMI_SHADER_DIR;
    std::string scene = "garden";
    std::string userDirectory;
    rhi::ValidationMode validation = rhi::ValidationMode::Off;
    bool hdr = false;
};

[[nodiscard]] Result<Options> parseOptions(std::span<const char* const> args) {
    Options options;
    const std::map<std::string_view, std::string*> texts{{"--assets", &options.assets},
                                                         {"--scene", &options.scene},
                                                         {"--shaders", &options.shaders},
                                                         {"--user-dir", &options.userDirectory}};
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view name = args[i];
        if (name == "--hdr") {
            options.hdr = true;
            continue;
        }
        const auto text = texts.find(name);
        const bool known = text != texts.end() || name == "--validation";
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
        const auto mode = app::parseValidation(value);
        if (!mode) {
            return makeError(ErrorCode::InvalidArgument, "bad value for --validation");
        }
        options.validation = *mode;
    }
    return options;
}

/// The file that the scene was cooked from.
[[nodiscard]] Result<editor::SceneFile> openSource(const Options& options, const Guid& scene) {
    const auto sources = cooker::sourceFiles(options.assets);
    if (!sources) {
        return std::unexpected(sources.error());
    }
    const auto source = sources->find(scene);
    if (source == sources->end()) {
        return makeError(ErrorCode::NotFound, "the source of the scene is not known: cook again");
    }
    return editor::SceneFile::open(source->second);
}

[[nodiscard]] Result<std::unique_ptr<Editor>> openScene(const Options& options) {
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
    auto assets = runtime::AssetLibrary::open(options.assets);
    if (!assets) {
        return std::unexpected(assets.error());
    }
    if (auto enabled = assets->enableStreaming(); !enabled) {
        return std::unexpected(enabled.error());
    }
    const runtime::cooked::ManifestEntry* entry = assets->manifest().findByName(options.scene);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound,
                         "no \"" + options.scene + "\" scene in " + options.assets);
    }
    if (const auto loaded =
            assets->preload(**renderer, entry->guid, std::numeric_limits<double>::infinity());
        !loaded) {
        return std::unexpected(loaded.error());
    }
    auto file = openSource(options, entry->guid);
    if (!file) {
        return std::unexpected(file.error());
    }
    runtime::Registry scene = file->document().scene();
    scene.resource<runtime::Level>().scene = entry->guid; // As loadScene() does it.
    auto builder = runtime::FrameBuilder::create(**renderer);
    if (!builder) {
        return std::unexpected(builder.error());
    }
    auto opened = runtime::SimulationLibrary::open(options.assets);
    if (!opened) {
        return std::unexpected(opened.error());
    }
    auto library = std::make_unique<runtime::SimulationLibrary>(std::move(*opened));
    auto world = runtime::World::create(std::move(scene), nullptr, library.get());
    if (!world) {
        return std::unexpected(world.error());
    }
    world->setPaused(true); // The edit world never ticks (RFC 0006 §3.2).
    return std::make_unique<Editor>(Editor{.jobs = std::move(*jobs),
                                           .device = std::move(*device),
                                           .renderer = std::move(*renderer),
                                           .assets = std::move(*assets),
                                           .library = std::move(library),
                                           .file = std::move(*file),
                                           .world = std::move(*world),
                                           .builder = std::move(*builder)});
}

/// Tells the inspector what fields can name.
void showAssets(Editor& e) {
    std::vector<editor::AssetName> assets;
    for (const runtime::cooked::ManifestEntry& entry : e.assets.manifest().entries) {
        assets.push_back({.guid = entry.guid,
                          .type = entry.type,
                          .name = std::string(runtime::Manifest::nameOf(entry))});
    }
    e.shell->setAssets(std::move(assets));
}

/// The panels as the last run left them; without a file, or with a broken one, where they start.
void restorePanels(Editor& e, const Options& options) {
    const auto directories = platform::userDirectories("dev.kagami.editor", options.userDirectory);
    if (!directories) {
        logWarn("editor: the panels are not kept: {}", directories.error().message);
        return;
    }
    e.panelFile = directories->config / "panels.txt";
    std::error_code error;
    if (std::filesystem::exists(e.panelFile, error)) {
        const auto bytes = platform::readFile(e.panelFile);
        const auto restored = bytes.and_then([&](const std::vector<std::byte>& data) {
            std::string text(data.size(), '\0');
            std::ranges::transform(data, text.begin(),
                                   [](std::byte b) { return std::to_integer<char>(b); });
            return e.shell->setPanels(text);
        });
        if (!restored) {
            logWarn("editor: {}: {}", e.panelFile.string(), restored.error().message);
        }
    }
    e.savedPanels = e.shell->panelText();
}

void savePanels(Editor& e) {
    if (e.panelFile.empty()) {
        return;
    }
    std::string text = e.shell->panelText();
    if (text == e.savedPanels) {
        return;
    }
    if (auto written = platform::writeFileAtomic(e.panelFile, std::as_bytes(std::span(text)));
        !written) {
        logWarn("editor: {}: {}", e.panelFile.string(), written.error().message);
    }
    e.savedPanels = std::move(text); // One warning for each layout is enough.
}

[[nodiscard]] Result<void> openWindow(Editor& e, const Options& options) {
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
        e.world.registry(), options.scene, e.ui->fonts(), e.ui->chain(), e.ui->numbers(),
        platform::userLocale().starts_with("zh") ? editor::Language::Chinese
                                                 : editor::Language::English);
    showAssets(e);
    restorePanels(e, options);
    // KagamiCheckStrip.cmake looks for the first line.
    logInfo("editor: F4 changes between the work view and the full view");
    logInfo("editor: hold right mouse over the scene to look, W/A/S/D/Q/E move, Shift faster, "
            "wheel adjusts EV100, R returns to the scene camera");
    return {};
}

[[nodiscard]] Result<void> routeEvents(Editor& e) {
    std::vector<platform::WindowEvent> events;
    if (auto polled = e.window->pollEvents(events); !polled) {
        return std::unexpected(polled.error());
    }
    for (const platform::WindowEvent& event : events) {
        if (std::holds_alternative<platform::CloseRequestedEvent>(event.payload)) {
            editor::quit(e);
        }
        if (const auto* focus = std::get_if<platform::FocusEvent>(&event.payload)) {
            e.focused = focus->focused;
        }
        if (!e.shell->route(event.payload)) {
            e.fly.handle(event);
        }
    }
    return {};
}

void hotReload(Editor& e) {
    const auto reloaded = e.assets.reload(*e.renderer);
    if (!reloaded) {
        logWarn("hot reload: {}", reloaded.error().message);
    } else if (*reloaded != 0) {
        showAssets(e);
        e.builder.invalidateHistory();
        e.redraw.sceneChanged();
    }
}

/// Brings the panels and the view up to `now`, and tells `redraw` what changed. Returns where the
/// scene goes.
[[nodiscard]] renderer::TargetRect update(Editor& e, platform::Extent window, std::uint64_t now) {
    // A transition does not jump over a frame that took long.
    constexpr float kLongest = 1.0F / 30.0F;
    const auto seconds =
        static_cast<float>(static_cast<double>(now - std::exchange(e.lastUpdate, now)) * 1e-9);
    if (e.shell->layout({window.width, window.height, e.window->contentScale()},
                        std::min(seconds, kLongest))) {
        e.ui->draw(e.shell->tree());
        e.redraw.overlayChanged();
    }
    e.shell->tree().sync(*e.window);

    if (e.shell->takeCameraReset()) {
        e.fly.reset();
    }
    const bool moved = e.fly.update(e.world.camera(), now);
    const float exposure = e.shell->exposureOffset();
    if (moved || std::exchange(e.exposure, exposure) != exposure) {
        e.redraw.sceneChanged();
    }
    const renderer::TargetRect scene = e.shell->sceneRect();
    const bool first = e.lastDrawn == 0;
    if (e.redraw.resize(scene.extent) && !first) {
        e.resized = now;
    } else if (e.resized && now - *e.resized > kCoarseTime) {
        e.resized.reset();
        e.redraw.sceneChanged();
    }
    return scene;
}

[[nodiscard]] Result<void> renderScene(Editor& e, const renderer::FrameTarget& target,
                                       std::uint64_t now) {
    auto frame = e.builder.build(e.world, e.assets, *e.renderer);
    if (!frame) {
        return std::unexpected(frame.error());
    }
    e.fly.apply(*frame);
    frame->camera.ev100 += e.exposure; // It belongs to the view.
    constexpr double kLongest = 0.1;
    frame->deltaSeconds =
        static_cast<float>(std::min(static_cast<double>(now - e.lastDrawn) * 1e-9, kLongest));
    if (e.resized) {
        // A fixed scale needs no search for one that fits, at each size of a drag.
        frame->upscaling = renderer::Taau{.renderScale = 0.5F};
    } else {
        frame->upscaling = renderer::FitMemory{};
    }
    return e.renderer->renderFrame(*frame, target);
}

/// Draws and presents a frame; false if the window takes none now.
[[nodiscard]] Result<bool> draw(Editor& e, renderer::SceneMode mode,
                                const renderer::TargetRect& scene, std::uint64_t now) {
    if (auto begun = e.device->beginFrame(); !begun) {
        return std::unexpected(begun.error());
    }
    const auto acquired = e.device->acquireNextImage(e.swapchain, e.window->framebufferExtent());
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    if (!acquired->has_value()) {
        return false;
    }
    const rhi::SwapchainInfo info = e.device->swapchainInfo(e.swapchain);
    const auto preset = info.encoding == rhi::DisplayEncoding::Sdr
                            ? renderer::DrtPreset::Sdr
                            : renderer::DrtPreset::Hdr1000Rec2020;
    const renderer::DisplayTransform transform =
        renderer::drtPreset(preset, renderer::DrtLook::Aces, 0.0, std::nullopt);
    e.device->setHdrMetadata(e.swapchain, renderer::hdrMetadata(transform));
    renderer::FrameTarget target{.swapchain = e.swapchain,
                                 .swapchainImage = (*acquired)->texture,
                                 .extent = info.extent,
                                 .encoding = info.encoding,
                                 .displayTransform = transform,
                                 .overlay = e.ui->recorder(),
                                 .scene = mode};
    if (mode != renderer::SceneMode::None) {
        target.viewport = scene;
    }
    const auto rendered = mode == renderer::SceneMode::RenderAndHold
                              ? renderScene(e, target, now)
                              : e.renderer->renderFrame({}, target);
    if (!rendered) {
        e.device->abandonAcquiredImage(e.swapchain);
        return std::unexpected(rendered.error());
    }
    if (auto presented = e.device->present(e.swapchain); !presented) {
        return std::unexpected(presented.error());
    }
    e.redraw.drawn(mode);
    e.lastDrawn = now;
    return true;
}

/// Loads what the last frame asked for. The scene is not settled before all of it is there.
[[nodiscard]] Result<void> stream(Editor& e) {
    if (auto streamed = e.assets.stream(*e.renderer); !streamed) {
        return streamed;
    }
    if (e.assets.streamingReads() > 0 ||
        e.renderer->stats().accelerationStructures.uploadedBytes > 0) {
        e.redraw.sceneChanged();
    }
    return {};
}

/// The panels show while the pipelines of the scene build, which takes seconds at the first start.
[[nodiscard]] Result<void> checkPipelines(Editor& e) {
    if (e.pipelinesReady) {
        return {};
    }
    const auto progress = e.renderer->pipelineProgress();
    if (!progress) {
        return std::unexpected(progress.error());
    }
    e.pipelinesReady = progress->done();
    return {};
}

/// One turn of the loop; false when the user has quit.
[[nodiscard]] Result<bool> step(Editor& e) {
    if (auto routed = routeEvents(e); !routed) {
        return std::unexpected(routed.error());
    }
    editor::applyActions(e);
    if (e.quit) {
        return false;
    }
    const std::uint64_t now = platform::monotonicNanoseconds();
    const platform::Extent window = e.window->framebufferExtent();
    if (window.width == 0 || window.height == 0 ||
        (!e.focused && now - e.lastDrawn < kBackgroundInterval)) {
        std::this_thread::sleep_for(kIdleWait);
        return true;
    }
    if (auto checked = checkPipelines(e); !checked) {
        return std::unexpected(checked.error());
    }
    hotReload(e);
    const renderer::TargetRect scene = update(e, window, now);
    const bool visible = e.pipelinesReady && scene.extent.width >= kLeastPixels &&
                         scene.extent.height >= kLeastPixels;
    const auto mode = e.redraw.next(visible);
    if (!mode) {
        savePanels(e);
        std::this_thread::sleep_for(kIdleWait);
        return true;
    }
    const auto drawn = draw(e, *mode, scene, now);
    if (!drawn) {
        return drawn;
    }
    if (!*drawn) {
        std::this_thread::sleep_for(kIdleWait);
        return true;
    }
    if (*mode == renderer::SceneMode::RenderAndHold) {
        if (auto streamed = stream(e); !streamed) {
            return std::unexpected(streamed.error());
        }
    }
    // Before the events of the next frame.
    return e.device->waitForInput().transform([] { return true; });
}

[[nodiscard]] Result<void> run(const Options& options) {
    auto opened = openScene(options);
    if (!opened) {
        return std::unexpected(opened.error());
    }
    Editor& e = **opened;
    if (auto ready = openWindow(e, options); !ready) {
        return ready;
    }
    for (;;) {
        const auto open = step(e);
        if (!open) {
            return std::unexpected(open.error());
        }
        if (!*open) {
            savePanels(e);
            return e.device->waitIdle();
        }
    }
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
    if (auto result = run(*options); !result) {
        kagami::logError("{}", result.error().message);
        return 1;
    }
    return 0;
}

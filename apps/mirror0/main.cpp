// SPDX-License-Identifier: Apache-2.0
// Mirror-0 viewer (docs/prototype.md): the test room in a window (SDR or HDR10) or offscreen,
// optionally driven by an MCP client over stdio.
//
//   kagami_mirror0 [--offscreen] [--frames N] [--mcp [--project DIR]] [--hdr]
//                  [--frame-generation] [--editor-trial]
//                  [--perf [--camera-path NAME] [--fixed-scale]]
//                  [--origin-km X]
//                  [--validation off|core|sync|gpuav] [--quality low|medium|high|ultra]
//                  [--gi-rate full|checkerboard|quarter] [--fog-grid ultra|high|medium]
//                  [--upscaler taau|fsr3|dlss|dlss-rr|fsr4|xess]
//                  [--memory 8gb|12gb] [--assets DIR] [--shaders DIR] [--scene NAME]
//                  [--bloom X] [--flare X] [--glare X] [--vignette X] [--look aces|agx]
//                  [--drt hdr500|hdr1000|hdr2000|hdr4000|hdr1000-rec2020|matched]
//                  [--capture DIR [--animate] [--pan X] [--dump-denoiser SEED]]
//                  [--sequence TRACK (--out DIR [--exr] | --benchmark) [--animate]]
//
// --assets names a kagami_cook output holding the "mirror0" scene (default: the build tree's
// cook of assets/mirror0, made by the kagami_mirror0_assets target). Re-cooking while the viewer
// runs (kagami_cook --watch) hot-reloads changed models at the next frame boundary.
//
// --scene picks the cooked scene to load (default "mirror0").
//
// --capture writes the scene's optical gallery captures (docs/rendering.md §15) to DIR and exits:
// a Converge reference of --frames frames (default 4096) and the Temporal frame 64 frames after a
// camera cut, each as SDR and false-color PNGs, plus luminance telemetry. Implies --offscreen.
// With --animate, each Temporal frame runs one simulation tick (particles, moving bodies); the
// Converge frames always see a frozen world. --pan X yaws the camera at X rad/s over the Temporal
// frames (at most 2 pi), ending at the scene camera, so the capture shows camera motion blur.
// --dump-denoiser also writes the denoiser dataset of docs/rfc/0005-neural-denoising.md §4.2
// to DIR/<scene>.dn/, its crops placed by SEED.
//
// --perf renders the A4 measurement scene offscreen at 2560x1440 (TAAU with dynamic resolution
// from at most 1920x1080) and fails when the memory or frame budget is exceeded, or a GPU with a
// recorded scale needs a lower one to hold the frame budget (docs/rendering.md §12). With
// --camera-path, it measures G-budget instead (docs/geometry.md §2): the scene as cooked, without
// the sphere field, while the view replays path NAME of DIR/<scene>.cameras.json in a loop.
// --fixed-scale renders 1920x1080 throughout, to compare the cost of two builds; only the memory
// budget applies then.
//
// --quality applies a quality tier's settings (docs/rendering.md §12.1; default high).
// Later --gi-rate and --fog-grid options override their corresponding settings.
//
// --upscaler picks the temporal upscaler (docs/rendering.md §7; default taau).
//
// --bloom, --flare, --glare and --vignette set the bloom, lens-flare, aperture-glare and vignette
// intensities (docs/rendering.md §11; default 0, off), each in [0, 1]. Glare needs the scene
// camera's blade count.
//
// --look picks the display rendering transform (docs/rendering.md §10.3; default aces); --drt
// picks the HDR preset of a --hdr window (default hdr1000-rec2020; matched follows the display's
// reported peak and primaries). SDR output always uses the 100 cd/m^2 Rec.709 transform.
//
// --memory selects the GPU memory budgets: the 8 GB baseline (default) or the 12 GB tier, which
// native 4K internal resolution needs. --capture keeps the whole scene resident, so it raises the
// budgets for scene data; the tier then limits only what a frame allocates.
//
// --project lets MCP clients save scenes (scene_save) as .json files below the existing directory
// DIR or a /tmp/kagami-* directory. Without it, they cannot write files.
//
// With --mcp, stdout carries only JSON-RPC; logs go to stderr. Without a frame limit the viewer
// runs until the window closes or, offscreen, until stdin reaches end of file.

#include "capture.hpp"
#ifdef KAGAMI_EDITOR_TRIAL
#include "overlay.hpp"
#endif
#if KAGAMI_DEBUG_OVERLAY
#include "debug_panel.hpp"
#endif
#include "fly_camera.hpp"
#include "loading_screen.hpp"
#include "options.hpp"
#include "perf.hpp"
#include "sequence.hpp"
#include "sound.hpp"

#include <kagami/agent_mcp/session.hpp>
#include <kagami/agent_mcp/stdio.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/input.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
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
using mirror0::Options;

constexpr auto kMinimizedWait = std::chrono::milliseconds(16);

struct Viewer {
    // Builds the device's pipelines asynchronously, so it outlives the device.
    std::unique_ptr<JobSystem> jobs;
    // Declared first so it is destroyed last: the swapchain the device releases on destruction
    // still references the window's surface.
    std::unique_ptr<platform::Window> window;
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<renderer::Renderer> renderer;
    runtime::AssetLibrary assets;
    std::unique_ptr<runtime::SimulationLibrary> library; ///< `world` points to it.
    runtime::World world;
    runtime::FrameBuilder builder;
    rhi::SwapchainHandle swapchain;
    mirror0::FlyCamera fly;
#ifdef KAGAMI_EDITOR_TRIAL
    std::unique_ptr<editor::Overlay> editorUi;
#endif
    app::LevelLoader levels;
    std::unique_ptr<app::Sound> sound;           ///< Of the window.
    std::unique_ptr<app::LoadingScreen> loading; ///< Of the window.
#if KAGAMI_DEBUG_OVERLAY
    std::unique_ptr<mirror0::DebugPanel> panel; ///< Of the window.
#endif
};

[[nodiscard]] Result<void> attachWindow(Viewer& v, const Options& options);

[[nodiscard]] Result<std::unique_ptr<Viewer>> setUp(const Options& options) {
    auto jobs = JobSystem::create({});
    if (!jobs) {
        return std::unexpected(jobs.error());
    }
    const auto& tier = options.memory12Gb ? rhi::k12GbMemoryBudgets : rhi::kDefaultMemoryBudgets;
    auto device = rhi::Device::create(rhi::DeviceDesc{
        .applicationName = "kagami_mirror0",
        .validation = options.validation,
        .presentation = !options.offscreen,
        .jobs = jobs->get(),
        .memoryBudgets = options.capture.empty() ? tier : mirror0::captureBudgets(tier)});
    if (!device) {
        return std::unexpected(device.error());
    }
    auto renderer = renderer::Renderer::create(
        **device, {.shaderDirectory = options.shaders, .fogGrid = options.fogGrid});
    if (!renderer) {
        return std::unexpected(renderer.error());
    }
    auto assets = runtime::AssetLibrary::open(options.assets);
    if (!assets) {
        return makeError(assets.error().code,
                         assets.error().message +
                             " (cook it with: cmake --build --preset <preset> --target "
                             "kagami_mirror0_assets)");
    }
    if (options.streaming()) {
        if (auto enabled = assets->enableStreaming(); !enabled) {
            return std::unexpected(enabled.error());
        }
    }
    const runtime::cooked::ManifestEntry* sceneEntry = assets->manifest().findByName(options.scene);
    if (sceneEntry == nullptr) {
        return makeError(ErrorCode::NotFound,
                         "no \"" + options.scene + "\" scene in " + options.assets);
    }
    auto scene = assets->loadScene(**renderer, sceneEntry->guid);
    if (!scene) {
        return std::unexpected(scene.error());
    }
    const Vec3d origin{options.originKm * 1000.0, 0.0, 0.0};
    runtime::translateScene(*scene, origin);
    if (options.perf && options.cameraPath.empty()) {
        if (auto added = mirror0::addPerfField(**renderer, *assets, *scene, origin); !added) {
            return std::unexpected(added.error());
        }
    }
    auto builder = runtime::FrameBuilder::create(**renderer);
    if (!builder) {
        return std::unexpected(builder.error());
    }
    auto opened = runtime::SimulationLibrary::open(options.assets);
    if (!opened) {
        return std::unexpected(opened.error());
    }
    auto library = std::make_unique<runtime::SimulationLibrary>(std::move(*opened));
    auto world = runtime::World::create(std::move(*scene), nullptr, library.get());
    if (!world) {
        return std::unexpected(world.error());
    }
    auto viewer = std::make_unique<Viewer>(Viewer{.jobs = std::move(*jobs),
                                                  .device = std::move(*device),
                                                  .renderer = std::move(*renderer),
                                                  .assets = std::move(*assets),
                                                  .library = std::move(library),
                                                  .world = std::move(*world),
                                                  .builder = std::move(*builder)});
    if (!options.offscreen) {
        if (auto attached = attachWindow(*viewer, options); !attached) {
            return std::unexpected(attached.error());
        }
    }
    return viewer;
}

Result<void> attachWindow(Viewer& v, const Options& options) {
    auto window = platform::Window::create({.title = "Kagami Mirror-0"});
    if (!window) {
        return std::unexpected(window.error());
    }
    v.window = std::move(*window);
    auto sound = app::openSound(*v.jobs, KAGAMI_DEFAULT_HRTF);
    if (!sound) {
        return std::unexpected(sound.error());
    }
    v.sound = std::move(*sound);
    auto swapchain = v.device->createSwapchain(rhi::SwapchainDesc{
        .window = v.window->nativeHandle(),
        .extent = v.window->framebufferExtent(),
        .preferredEncoding = options.hdr ? rhi::DisplayEncoding::Hdr10 : rhi::DisplayEncoding::Sdr,
        .frameGeneration = options.frameGeneration,
        .debugName = "mirror0"});
    if (!swapchain) {
        return std::unexpected(swapchain.error());
    }
    v.swapchain = *swapchain;
    auto loading = app::LoadingScreen::create(*v.device, options.shaders);
    if (!loading) {
        return std::unexpected(loading.error());
    }
    v.loading = std::move(*loading);
#ifdef KAGAMI_EDITOR_TRIAL
    if (options.editorTrial) {
        v.world.setPaused(true);
        v.editorUi = std::make_unique<editor::Overlay>(*v.jobs);
        if (auto ready = v.editorUi->init(v.world.registry(), *v.device, options.shaders); !ready) {
            return ready;
        }
    }
#endif
#if KAGAMI_DEBUG_OVERLAY
    if (!options.editorTrial) {
        auto panel = mirror0::DebugPanel::create(*v.device, options.shaders);
        if (!panel) {
            return std::unexpected(panel.error());
        }
        v.panel = std::move(*panel);
        logInfo("mirror0: F3 shows the debug panel");
    }
#endif
    logInfo("mirror0 controls: hold right mouse to look, W/A/S/D/Q/E move, Shift faster, "
            "wheel adjusts EV100, R returns to the scene camera");
    if (v.device->swapchainInfo(v.swapchain).encoding == rhi::DisplayEncoding::Hdr10) {
        if (!v.device->optionalFeatures().hdrMetadata) {
            logWarn("no VK_EXT_hdr_metadata: the display is not told the peak of the content");
        }
    } else if (options.hdr) {
        logWarn("HDR10 unavailable on this surface; presenting SDR");
    }
    if (options.frameGeneration && !v.device->swapchainInfo(v.swapchain).frameGeneration) {
        logWarn("frame generation is unavailable; see docs/rendering.md §7.10");
    }
    return {};
}

/// The world as the window shows it.
[[nodiscard]] Result<renderer::FrameDesc> buildFrame(Viewer& v, const agent_mcp::Session& session,
                                                     const Options& options,
                                                     std::uint64_t sinceLastFrame) {
    auto frame = v.builder.build(v.world, v.assets, *v.renderer);
    if (!frame) {
        return std::unexpected(frame.error());
    }
    // The fly camera is for scenes without a camera of their own.
    if (!v.world.registry().resource<runtime::CameraView>().entity.isValid()) {
        v.fly.apply(v.world.camera(), *frame, platform::monotonicNanoseconds());
    }
    v.sound->player.update(v.world, v.assets, {frame->camera.position, frame->camera.rotation},
                           sinceLastFrame, &v.renderer->acoustics());
    frame->deltaSeconds = static_cast<float>(static_cast<double>(sinceLastFrame) * 1e-9);
    frame->acousticSources = v.sound->player.acousticSources();
    session.applyGraphics(*frame);
    frame->bloom = options.bloom;
    frame->flare = options.flare;
    frame->glare = options.glare;
    frame->vignette = options.vignette;
    return frame;
}

/// Keeps audio advancing and yields the CPU while the window has a zero extent (minimized).
void idleMinimized(Viewer& v, std::uint64_t sinceLastFrame) {
    if (v.sound) {
        const runtime::Camera& camera = v.world.camera();
        v.sound->player.update(v.world, v.assets, {camera.position, camera.rotation},
                               sinceLastFrame, &v.renderer->acoustics());
    }
    std::this_thread::sleep_for(kMinimizedWait);
}

/// Hands the events of the window to the first that takes them; false when the window asked to
/// close.
[[nodiscard]] Result<bool> routeEvents(Viewer& v) {
    std::vector<platform::WindowEvent> events;
    if (auto polled = v.window->pollEvents(events); !polled) {
        return std::unexpected(polled.error());
    }
    for (const platform::WindowEvent& event : events) {
        if (std::holds_alternative<platform::CloseRequestedEvent>(event.payload)) {
            return false;
        }
#if KAGAMI_DEBUG_OVERLAY
        if (v.panel && v.panel->handle(event)) {
            continue;
        }
#endif
#ifdef KAGAMI_EDITOR_TRIAL
        if (v.editorUi && v.editorUi->trial->route(event.payload)) {
            continue;
        }
#endif
        v.fly.handle(event);
    }
    return true;
}

#ifdef KAGAMI_EDITOR_TRIAL
/// Shows the panels of the editor trial, whose exposure belongs to the view.
void showEditor(Viewer& v, platform::Extent extent, renderer::FrameTarget& target,
                renderer::FrameDesc& frame) {
    if (!v.editorUi) {
        return;
    }
    target.overlay = v.editorUi->build({extent.width, extent.height, v.window->contentScale()});
    frame.camera.ev100 += v.editorUi->trial->exposureOffset();
    v.editorUi->trial->tree().sync(*v.window);
}
#endif

/// Renders and presents one window frame; false when the window asked to close.
[[nodiscard]] Result<bool> windowFrame(Viewer& v, const agent_mcp::Session& session,
                                       const Options& options, std::uint64_t sinceLastFrame) {
    if (auto waited = v.device->waitForInput(); !waited) {
        return std::unexpected(waited.error());
    }
    if (auto open = routeEvents(v); !open || !*open) {
        return open;
    }
    const platform::Extent extent = v.window->framebufferExtent();
    if (extent.width == 0 || extent.height == 0) {
        idleMinimized(v, sinceLastFrame);
        return true;
    }
    if (auto begun = v.device->beginFrame(); !begun) {
        return std::unexpected(begun.error());
    }
    auto acquired = v.device->acquireNextImage(v.swapchain, extent);
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    if (!acquired->has_value()) {
        idleMinimized(v, sinceLastFrame);
        return true; // Zero extent reported by the swapchain: nothing to present.
    }
    const rhi::SwapchainInfo info = v.device->swapchainInfo(v.swapchain);
    const platform::DisplayColorInfo display = v.window->displayColorInfo();
    const renderer::DrtPreset preset =
        info.encoding == rhi::DisplayEncoding::Sdr ? renderer::DrtPreset::Sdr : options.drt;
    const renderer::DisplayTransform transform =
        renderer::drtPreset(preset, options.look, display.peakNits, display.primaries);
    v.device->setHdrMetadata(v.swapchain, renderer::hdrMetadata(transform));
    renderer::FrameTarget target{.swapchain = v.swapchain,
                                 .swapchainImage = (*acquired)->texture,
                                 .extent = info.extent,
                                 .encoding = info.encoding,
                                 .displayTransform = transform};
    // The panel must be recorded once built, so a loading screen builds none. Neither does it build
    // the old level, whose assets are gone.
    Result<renderer::FrameDesc> frame;
    if (const std::optional<float> progress = v.levels.progress()) {
        target.scene3d = false;
        target.overlay = v.loading->build(*progress, info.extent);
    } else {
#ifdef KAGAMI_EDITOR_TRIAL
        if (v.editorUi) {
            v.editorUi->apply(v.world, v.builder);
        }
#endif
        frame = buildFrame(v, session, options, sinceLastFrame);
        if (!frame) {
            v.device->abandonAcquiredImage(v.swapchain);
            return std::unexpected(frame.error());
        }
        const auto* fit = std::get_if<renderer::FitMemory>(&frame->upscaling);
        if (v.window->interactivelyResizing() && !options.mcp && !options.frameGeneration &&
            fit != nullptr && fit->upscaler == renderer::Upscaler::Taau && !fit->frameBudgetMs) {
            // Keep the output at the new window size while reducing work between configure events.
            frame->upscaling = renderer::Taau{.renderScale = 0.5F};
        }
#if KAGAMI_DEBUG_OVERLAY
        if (v.panel) {
            target.overlay = v.panel->build(v.renderer->stats(), v.device->timestampPeriod(),
                                            {.width = info.extent.width,
                                             .height = info.extent.height,
                                             .scale = v.window->contentScale()},
                                            platform::monotonicNanoseconds());
        }
#endif
#ifdef KAGAMI_EDITOR_TRIAL
        showEditor(v, info.extent, target, *frame);
#endif
    }
    if (auto rendered = v.renderer->renderFrame(*frame, target); !rendered) {
        v.device->abandonAcquiredImage(v.swapchain);
        return std::unexpected(rendered.error());
    }
#if KAGAMI_DEBUG_OVERLAY
    if (v.panel) {
        if (const auto text = v.panel->takeTextInputState()) {
            v.window->setTextInput(*text);
        }
    }
#endif
    if (auto presented = v.device->present(v.swapchain); !presented) {
        return std::unexpected(presented.error());
    }
    return true;
}

void updateLevel(Viewer& v, double budgetSeconds) {
    v.levels.update({.world = v.world,
                     .assets = v.assets,
                     .renderer = *v.renderer,
                     .builder = v.builder,
                     .player = v.sound ? &v.sound->player : nullptr},
                    budgetSeconds);
}

/// Applies queued MCP messages at a frame boundary; false once stdin closed.
[[nodiscard]] bool pumpMcp(agent_mcp::StdioTransport& transport, agent_mcp::Session& session) {
    for (const std::string& line : transport.poll()) {
        if (auto reply = session.handle(line)) {
            agent_mcp::StdioTransport::send(*reply);
        }
    }
    return !transport.closed();
}

/// Renders one frame (windowed or offscreen); false when the window closed.
[[nodiscard]] Result<bool> renderStep(Viewer& v, agent_mcp::Session& session,
                                      mirror0::PerfRecorder& perf, const Options& options,
                                      std::uint64_t sinceLastFrame) {
    if (v.window) {
        return windowFrame(v, session, options, sinceLastFrame);
    }
    if (auto rendered = session.renderView(renderer::Readback::None, {0, 0},
                                           renderer::Accumulation::Temporal, false);
        !rendered) {
        return std::unexpected(rendered.error());
    }
    if (options.perf) {
        perf.record(v.renderer->stats(), v.device->timestampPeriod());
    }
    return true;
}

/// --capture: writes the gallery captures of the loaded scene.
[[nodiscard]] Result<void> capture(Viewer& v, agent_mcp::Session& session, const Options& options) {
    const std::uint64_t frames =
        options.frames == 0 ? std::uint64_t{mirror0::kGalleryConvergeFrames} : options.frames;
    if (frames > mirror0::kGalleryConvergeFrames) {
        return makeError(ErrorCode::InvalidArgument, "--capture takes at most 4096 frames");
    }
    std::optional<std::uint32_t> dumpSeed;
    if (!options.dumpSeed.empty()) {
        dumpSeed = app::parseNumber<std::uint32_t>(options.dumpSeed);
        if (!dumpSeed) {
            return makeError(ErrorCode::InvalidArgument, "bad value for --dump-denoiser");
        }
    }
    session.setGiRate(options.giRate);
    session.setPost(options.bloom, options.flare, options.glare, options.vignette);
    session.setTransport(options.subsurface, options.ultraTransmission);
    session.setLook(options.look);
    session.setUpscaling(renderer::Taau{.renderScale = 1.0F, .upscaler = options.upscaler});
    auto captured = mirror0::captureGallery(
        session, v.world, options.capture, options.scene, static_cast<std::uint32_t>(frames),
        {.animate = options.animate, .panRate = options.pan}, dumpSeed);
    if (!captured) {
        return captured;
    }
    return v.device->waitIdle();
}

[[nodiscard]] const mirror0::PerfGate& perfGate(const Options& options) {
    return options.cameraPath.empty() ? mirror0::kA4Gate : mirror0::kGBudgetGate;
}

/// --perf: the measurement's extent and upscaling. Returns the cameras of the --camera-path
/// path, moved like the scene; empty without one.
[[nodiscard]] Result<std::vector<runtime::Camera>> setUpPerf(agent_mcp::Session& session,
                                                             const Options& options) {
    if (!options.perf) {
        return std::vector<runtime::Camera>{};
    }
    session.setExtent(mirror0::kPerfExtent);
    renderer::Taau upscaling{.renderScale = mirror0::kPerfScale, .upscaler = options.upscaler};
    if (!options.fixedScale) {
        upscaling.frameBudgetMs = perfGate(options).controllerMs;
    }
    session.setUpscaling(upscaling);
    if (options.cameraPath.empty()) {
        return std::vector<runtime::Camera>{};
    }
    return mirror0::loadCameraPath(std::filesystem::path(options.assets) /
                                       (options.scene + ".cameras.json"),
                                   options.cameraPath, Vec3d{options.originKm * 1000.0, 0.0, 0.0});
}

/// Points the view at frame `frame` of a looping camera path (none when `path` is empty).
void replay(agent_mcp::Session& session, std::span<const runtime::Camera> path,
            std::uint64_t frame) {
    if (path.empty()) {
        return;
    }
    const auto pose = [&](std::uint64_t i) {
        const runtime::Camera& camera = path[i % path.size()];
        return agent_mcp::Session::ViewPose{.position = camera.position,
                                            .rotation = camera.rotation};
    };
    session.setViewPose(pose(frame), pose(frame == 0 ? 0 : frame - 1));
}

[[nodiscard]] Result<runtime::CameraTrack> prepareSequence(const Options& options) {
    if (options.sequence.empty()) {
        return runtime::CameraTrack{};
    }
    auto track = mirror0::loadTrack(options.sequence, options.assets);
    if (track && !options.benchmark) {
        if (auto prepared = mirror0::prepareSequenceOutput(options.sequenceOutput); !prepared) {
            return std::unexpected(prepared.error());
        }
    }
    return track;
}

void hotReload(Viewer& v) {
    const auto reloaded = v.assets.reload(*v.renderer);
    if (!reloaded) {
        logWarn("hot reload: {}", reloaded.error().message);
    } else if (*reloaded != 0) {
        v.builder.invalidateHistory();
    }
}

[[nodiscard]] Result<void> runLoop(Viewer& v, agent_mcp::Session& session,
                                   const agent_mcp::Policy& policy, const Options& options) {
    std::optional<agent_mcp::StdioTransport> transport;
    if (options.mcp) {
        transport.emplace(policy.maxMessageBytes);
    }
    mirror0::PerfRecorder perf;
    auto loaded = setUpPerf(session, options);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    const std::vector<runtime::Camera> path = std::move(*loaded);
    std::uint64_t last = platform::monotonicNanoseconds();
    const bool idleOffscreenMcp = options.offscreen && options.mcp && options.frames == 0;
    for (std::uint64_t frame = 0; options.frames == 0 || frame < options.frames; ++frame) {
        if (idleOffscreenMcp) {
            transport->wait();
        }
        // Frame boundary: MCP edits land here, between two rendered frames. Exclude MCP work
        // (such as synchronous view_capture) from the simulation delta.
        const std::uint64_t beforeMcp = platform::monotonicNanoseconds();
        const bool open = !transport || pumpMcp(*transport, session);
        last += platform::monotonicNanoseconds() - beforeMcp;
        if (!open && options.frames == 0 && options.offscreen) {
            break;
        }
        hotReload(v);
        if (idleOffscreenMcp) {
            updateLevel(v, app::kLoadAtOnce); // After sim_step.
            continue;
        }
        const std::uint64_t now = platform::monotonicNanoseconds();
        const std::uint64_t sinceLastFrame = now - std::exchange(last, now);
        v.world.advance(sinceLastFrame);
        updateLevel(v, v.window ? app::kLoadPerFrame : app::kLoadAtOnce);
        replay(session, path, frame);
        const auto cont = renderStep(v, session, perf, options, sinceLastFrame);
        if (!cont) {
            return std::unexpected(cont.error());
        }
        if (!*cont) {
            break;
        }
        if (auto streamed = v.assets.stream(*v.renderer); !streamed) {
            return streamed;
        }
    }
    if (auto idle = v.device->waitIdle(); !idle || !options.perf) {
        return idle;
    }
    return perf.report(v.renderer->stats(), v.device->adapter(), perfGate(options),
                       !options.fixedScale);
}

[[nodiscard]] Result<void> run(const Options& options) {
    auto track = prepareSequence(options);
    if (!track) {
        return std::unexpected(track.error());
    }
    auto viewer = setUp(options);
    if (!viewer) {
        return std::unexpected(viewer.error());
    }
    Viewer& v = **viewer;
    const agent_mcp::Policy policy{.assetWrite = !options.project.empty(),
                                   .projectRoot = options.project};
    agent_mcp::Session session({.device = v.device.get(),
                                .renderer = v.renderer.get(),
                                .world = &v.world,
                                .assets = &v.assets,
                                .builder = &v.builder,
                                .audio = v.sound ? &v.sound->player : nullptr},
                               policy);
    if (!options.capture.empty()) {
        return capture(v, session, options);
    }
    if (v.window) {
        session.setUpscaling(renderer::FitMemory{.upscaler = options.upscaler});
    }
    session.setGiRate(options.giRate);
    session.setPost(options.bloom, options.flare, options.glare, options.vignette);
    session.setTransport(options.subsurface, options.ultraTransmission);
    session.setLook(options.look);
    if (!options.sequence.empty()) {
        return mirror0::playSequence(*track,
                                     {.bloom = options.bloom,
                                      .flare = options.flare,
                                      .glare = options.glare,
                                      .vignette = options.vignette,
                                      .look = options.look},
                                     {.dir = options.sequenceOutput, .exr = options.exr}, session,
                                     *v.renderer, *v.device, options.upscaler,
                                     options.animate ? &v.world : nullptr);
    }
    return runLoop(v, session, policy, options);
}

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): only std::bad_alloc can escape, which terminates.
int main(int argc, char** argv) {
    const auto options =
        mirror0::parseOptions(std::span<const char* const>(argv, static_cast<std::size_t>(argc)));
    if (!options) {
        kagami::logError("{}", options.error().message);
        return 2;
    }
    if (options->offscreen && options->frames == 0 && !options->mcp && options->capture.empty() &&
        options->sequence.empty()) {
        kagami::logError("--offscreen needs --frames, --mcp, --capture or --sequence");
        return 2;
    }
    if ((!options->cameraPath.empty() || options->fixedScale) && !options->perf) {
        kagami::logError("--camera-path and --fixed-scale need --perf");
        return 2;
    }
    if (!options->dumpSeed.empty() && options->capture.empty()) {
        kagami::logError("--dump-denoiser needs --capture");
        return 2;
    }
    if (auto result = run(*options); !result) {
        kagami::logError("{}", result.error().message);
        return 1;
    }
    return 0;
}

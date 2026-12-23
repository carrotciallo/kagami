// SPDX-License-Identifier: Apache-2.0
// Mirror-0 viewer (docs/prototype.md): the test room in a window (SDR or HDR10) or offscreen,
// optionally driven by an MCP client over stdio.
//
//   kagami_mirror0 [--offscreen] [--frames N] [--mcp] [--hdr]
//                  [--perf [--camera-path NAME] [--fixed-scale]]
//                  [--origin-km X]
//                  [--validation off|core|sync|gpuav] [--quality low|medium|high|ultra]
//                  [--gi-rate full|checkerboard|quarter] [--fog-grid ultra|high|medium]
//                  [--memory 8gb|12gb] [--assets DIR] [--shaders DIR] [--scene NAME]
//                  [--bloom X] [--flare X] [--glare X] [--vignette X] [--look aces|agx]
//                  [--drt hdr500|hdr1000|hdr2000|hdr4000|hdr1000-rec2020|matched]
//                  [--rr] [--capture DIR [--animate] [--pan X] [--dump-denoiser SEED]]
//                  [--sequence TRACK.json (--out DIR | --benchmark)]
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
// With --mcp, stdout carries only JSON-RPC; logs go to stderr. Without a frame limit the viewer
// runs until the window closes or, offscreen, until stdin reaches end of file.

#include "capture.hpp"
#if KAGAMI_DEBUG_OVERLAY
#include "debug_panel.hpp"
#endif
#include "fly_camera.hpp"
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
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace kagami; // NOLINT(google-build-using-namespace): application entry point.

struct Options {
    bool offscreen = false;
    bool mcp = false;
    bool hdr = false;
    bool perf = false;        ///< A4 measurement: implies --offscreen.
    bool fixedScale = false;  ///< --perf: no dynamic resolution, to compare costs.
    bool rr = false;          ///< Request native-resolution ray reconstruction.
    bool animate = false;     ///< --capture: Temporal frames tick the simulation.
    float pan = 0.0F;         ///< --capture: camera yaw rate over the Temporal frames, rad/s.
    std::uint64_t frames = 0; ///< 0: unlimited (--capture: the Converge frame count).
    double originKm = 0.0;
    rhi::ValidationMode validation = rhi::ValidationMode::Off;
    renderer::GiRate giRate = renderer::GiRate::Full;
    renderer::FogGrid fogGrid = renderer::FogGrid::High;
    bool subsurface = true;         ///< Ray-traced SSS (High and Ultra; docs/rendering.md §14).
    bool ultraTransmission = false; ///< Rough-glass and dispersion paths (Ultra; §9.2).
    float bloom = 0.0F;
    float flare = 0.0F;
    float glare = 0.0F;
    float vignette = 0.0F;
    renderer::DrtLook look = renderer::DrtLook::Aces;
    renderer::DrtPreset drt = renderer::DrtPreset::Hdr1000Rec2020;
    bool drtSet = false;
    bool memory12Gb = false; ///< --memory 12gb: the 12 GB memory tier instead of the 8 GB baseline.
    std::string assets = KAGAMI_MIRROR0_ASSET_DIR;
    std::string shaders = KAGAMI_SHADER_DIR;
    std::string scene = "mirror0";
    std::string capture;  ///< Gallery output directory; empty: no capture.
    std::string dumpSeed; ///< --capture: the denoiser dump's seed; empty: no dump.
    std::string sequence;
    std::string sequenceOutput;
    bool benchmark = false;
    std::string cameraPath; ///< --perf: the camera path replayed for G-budget; empty: A4.
    /// Textures and mesh pages stream (docs/geometry.md §6) in windows and on camera paths. MCP
    /// views, captures, sequences and A4 render from a fully resident scene.
    [[nodiscard]] bool streaming() const noexcept {
        return !cameraPath.empty() || (!offscreen && !mcp);
    }
};

template <typename T>
[[nodiscard]] std::optional<T> parseNumber(std::string_view text) {
    T value{};
    const char* last = std::to_address(text.end());
    const auto [end, error] = std::from_chars(std::to_address(text.begin()), last, value);
    return error == std::errc{} && end == last ? std::optional(value) : std::nullopt;
}

[[nodiscard]] std::optional<rhi::ValidationMode> parseValidation(std::string_view text) {
    if (text == "off") {
        return rhi::ValidationMode::Off;
    }
    if (text == "core") {
        return rhi::ValidationMode::Core;
    }
    if (text == "sync") {
        return rhi::ValidationMode::Synchronization;
    }
    if (text == "gpuav") {
        return rhi::ValidationMode::GpuAssisted;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<renderer::GiRate> parseGiRate(std::string_view text) {
    if (text == "full") {
        return renderer::GiRate::Full;
    }
    if (text == "checkerboard") {
        return renderer::GiRate::Checkerboard;
    }
    if (text == "quarter") {
        return renderer::GiRate::Quarter;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<renderer::FogGrid> parseFogGrid(std::string_view text) {
    if (text == "high") {
        return renderer::FogGrid::High;
    }
    if (text == "medium") {
        return renderer::FogGrid::Medium;
    }
    if (text == "ultra") {
        return renderer::FogGrid::Ultra;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<renderer::QualityTier> parseQuality(std::string_view text) {
    if (text == "low") {
        return renderer::QualityTier::Low;
    }
    if (text == "medium") {
        return renderer::QualityTier::Medium;
    }
    if (text == "high") {
        return renderer::QualityTier::High;
    }
    if (text == "ultra") {
        return renderer::QualityTier::Ultra;
    }
    return std::nullopt;
}

/// The boolean field a valueless option sets, or null.
[[nodiscard]] bool* flagOption(Options& options, std::string_view arg) {
    if (arg == "--fixed-scale") {
        return &options.fixedScale;
    }
    if (arg == "--benchmark") {
        return &options.benchmark;
    }
    if (arg == "--offscreen") {
        return &options.offscreen;
    }
    if (arg == "--mcp") {
        return &options.mcp;
    }
    if (arg == "--hdr") {
        return &options.hdr;
    }
    if (arg == "--rr") {
        return &options.rr;
    }
    if (arg == "--animate") {
        return &options.animate;
    }
    return nullptr;
}

/// The string field a text-valued option sets, or null.
[[nodiscard]] std::string* textOption(Options& options, std::string_view arg) {
    if (arg == "--assets") {
        return &options.assets;
    }
    if (arg == "--shaders") {
        return &options.shaders;
    }
    if (arg == "--scene") {
        return &options.scene;
    }
    if (arg == "--capture") {
        return &options.capture;
    }
    if (arg == "--sequence") {
        return &options.sequence;
    }
    if (arg == "--out") {
        return &options.sequenceOutput;
    }
    if (arg == "--camera-path") {
        return &options.cameraPath;
    }
    if (arg == "--dump-denoiser") {
        return &options.dumpSeed;
    }
    return nullptr;
}

/// --memory: whether the value selects the 12 GB tier.
[[nodiscard]] std::optional<bool> parseMemory(std::string_view text) {
    if (text == "8gb" || text == "12gb") {
        return text == "12gb";
    }
    return std::nullopt;
}

/// --pan limit: one turn per second.
constexpr float kMaxPanRate = 6.2831853F;

/// A post-processing intensity in [0, 1].
[[nodiscard]] std::optional<float> parseIntensity(std::string_view text) {
    const auto value = parseNumber<float>(text);
    return value && *value >= 0.0F && *value <= 1.0F ? value : std::nullopt;
}

/// The post-processing intensity a numeric option sets, or null.
[[nodiscard]] float* postOption(Options& options, std::string_view arg) {
    if (arg == "--bloom") {
        return &options.bloom;
    }
    if (arg == "--flare") {
        return &options.flare;
    }
    if (arg == "--glare") {
        return &options.glare;
    }
    if (arg == "--vignette") {
        return &options.vignette;
    }
    return nullptr;
}

/// Parses a --look, --drt or --memory value into `options`: null if `arg` is none of them, else
/// the value's validity.
[[nodiscard]] std::optional<bool> choiceOption(Options& options, std::string_view arg,
                                               std::string_view value) {
    if (arg == "--memory") {
        const auto tier12Gb = parseMemory(value);
        options.memory12Gb = tier12Gb.value_or(false);
        return tier12Gb.has_value();
    }
    using renderer::DrtLook;
    using renderer::DrtPreset;
    if (arg == "--look") {
        constexpr std::array<std::pair<std::string_view, DrtLook>, 2> kLooks{
            {{"aces", DrtLook::Aces}, {"agx", DrtLook::Agx}}};
        for (const auto& [name, look] : kLooks) {
            if (name == value) {
                options.look = look;
                return true;
            }
        }
        return false;
    }
    if (arg == "--drt") {
        constexpr std::array<std::pair<std::string_view, DrtPreset>, 6> kPresets{
            {{"hdr500", DrtPreset::Hdr500},
             {"hdr1000", DrtPreset::Hdr1000},
             {"hdr2000", DrtPreset::Hdr2000},
             {"hdr4000", DrtPreset::Hdr4000},
             {"hdr1000-rec2020", DrtPreset::Hdr1000Rec2020},
             {"matched", DrtPreset::Matched}}};
        for (const auto& [name, preset] : kPresets) {
            if (name == value) {
                options.drt = preset;
                options.drtSet = true;
                return true;
            }
        }
        return false;
    }
    return std::nullopt;
}

[[nodiscard]] Result<Options> validatePlayback(Options options) {
    if (options.sequence.empty()) {
        if (options.benchmark || !options.sequenceOutput.empty()) {
            return makeError(ErrorCode::InvalidArgument,
                             "--out and --benchmark require --sequence");
        }
    } else {
        if (options.benchmark == !options.sequenceOutput.empty() || options.mcp || options.perf ||
            !options.capture.empty() || options.frames != 0 || options.hdr || options.animate ||
            options.pan != 0.0F || !options.cameraPath.empty() || !options.dumpSeed.empty() ||
            options.drtSet) {
            return makeError(ErrorCode::InvalidArgument,
                             "--sequence requires exactly one of --out or --benchmark, and no "
                             "other playback or capture option");
        }
        options.offscreen = true;
    }
    return options;
}

[[nodiscard]] Result<Options> parseOptions(std::span<const char* const> args) {
    Options options;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        const std::string_view next = i + 1 < args.size() ? args[i + 1] : std::string_view{};
        bool consumed = true;
        bool valid = true;
        if (bool* flag = flagOption(options, arg)) {
            *flag = true;
            consumed = false;
        } else if (arg == "--perf") {
            options.perf = true;
            options.offscreen = true;
            consumed = false;
        } else if (arg == "--frames") {
            const auto n = parseNumber<std::uint64_t>(next);
            valid = n.has_value();
            options.frames = n.value_or(0);
        } else if (arg == "--origin-km") {
            const auto km = parseNumber<double>(next);
            valid = km.has_value();
            options.originKm = km.value_or(0.0);
        } else if (arg == "--validation") {
            const auto mode = parseValidation(next);
            valid = mode.has_value();
            options.validation = mode.value_or(rhi::ValidationMode::Off);
        } else if (arg == "--quality") {
            // Later flags can override individual settings.
            const auto tier = parseQuality(next);
            valid = tier.has_value();
            const auto selected = tier.value_or(renderer::QualityTier::High);
            options.giRate = renderer::qualityGiRate(selected);
            options.fogGrid = renderer::qualityFogGrid(selected);
            options.subsurface = selected >= renderer::QualityTier::High;
            options.ultraTransmission = selected == renderer::QualityTier::Ultra;
        } else if (arg == "--gi-rate") {
            const auto rate = parseGiRate(next);
            valid = rate.has_value();
            options.giRate = rate.value_or(renderer::GiRate::Full);
        } else if (arg == "--fog-grid") {
            const auto grid = parseFogGrid(next);
            valid = grid.has_value();
            options.fogGrid = grid.value_or(renderer::FogGrid::High);
        } else if (arg == "--pan") {
            const auto rate = parseNumber<float>(next);
            valid = rate && std::abs(*rate) <= kMaxPanRate;
            options.pan = rate.value_or(0.0F);
        } else if (float* intensity = postOption(options, arg)) {
            const auto value = parseIntensity(next);
            valid = value.has_value();
            *intensity = value.value_or(0.0F);
        } else if (const auto choice = choiceOption(options, arg, next)) {
            valid = *choice;
        } else if (std::string* text = textOption(options, arg)) {
            *text = next;
        } else {
            return makeError(ErrorCode::InvalidArgument, "unknown argument: " + std::string(arg));
        }
        if (!valid || (consumed && next.empty())) {
            return makeError(ErrorCode::InvalidArgument, "bad value for " + std::string(arg));
        }
        i += consumed ? 1 : 0;
    }
    options.offscreen = options.offscreen || !options.capture.empty();
    return validatePlayback(std::move(options));
}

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
    std::unique_ptr<mirror0::Sound> sound; ///< Of the window.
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
    auto sound = mirror0::openSound(*v.jobs);
    if (!sound) {
        return std::unexpected(sound.error());
    }
    v.sound = std::move(*sound);
    auto swapchain = v.device->createSwapchain(rhi::SwapchainDesc{
        .window = v.window->nativeHandle(),
        .extent = v.window->framebufferExtent(),
        .preferredEncoding = options.hdr ? rhi::DisplayEncoding::Hdr10 : rhi::DisplayEncoding::Sdr,
        .debugName = "mirror0"});
    if (!swapchain) {
        return std::unexpected(swapchain.error());
    }
    v.swapchain = *swapchain;
#if KAGAMI_DEBUG_OVERLAY
    auto panel = mirror0::DebugPanel::create(*v.device, options.shaders);
    if (!panel) {
        return std::unexpected(panel.error());
    }
    v.panel = std::move(*panel);
    logInfo("mirror0: F3 shows the debug panel");
#endif
    logInfo("mirror0 controls: hold right mouse to look, W/A/S/D/Q/E move, Shift faster, "
            "wheel adjusts EV100, R returns to the scene camera");
    if (v.device->swapchainInfo(v.swapchain).encoding == rhi::DisplayEncoding::Hdr10) {
        return v.device->setHdrMetadata(v.swapchain, rhi::HdrMetadata{});
    }
    if (options.hdr) {
        logWarn("HDR10 unavailable on this surface; presenting SDR");
    }
    return {};
}

/// Renders and presents one window frame; false when the window asked to close.
[[nodiscard]] Result<bool> windowFrame(Viewer& v, const Options& options,
                                       std::uint64_t sinceLastFrame) {
    std::vector<platform::WindowEvent> events;
    if (auto polled = v.window->pollEvents(events); !polled) {
        return std::unexpected(polled.error());
    }
    for (const platform::WindowEvent& event : events) {
        if (std::holds_alternative<platform::CloseRequestedEvent>(event.payload)) {
            return false;
        }
#if KAGAMI_DEBUG_OVERLAY
        if (v.panel->handle(event)) {
            continue;
        }
#endif
        v.fly.handle(event);
    }
    if (auto loaded = v.assets.loadPrefabs(*v.renderer, *v.library); !loaded) {
        return std::unexpected(loaded.error());
    }
    if (auto begun = v.device->beginFrame(); !begun) {
        return std::unexpected(begun.error());
    }
    const platform::Extent extent = v.window->framebufferExtent();
    auto acquired = v.device->acquireNextImage(v.swapchain, extent);
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    if (!acquired->has_value()) {
        return true; // Zero extent: nothing to present this frame.
    }
    auto frame = v.builder.build(v.world, v.assets, *v.renderer);
    if (!frame) {
        return std::unexpected(frame.error());
    }
    v.fly.apply(v.world.camera(), *frame, platform::monotonicNanoseconds());
    v.sound->player.update(v.world, v.assets, {frame->camera.position, frame->camera.rotation},
                           sinceLastFrame, &v.renderer->acoustics());
    frame->deltaSeconds = static_cast<float>(static_cast<double>(sinceLastFrame) * 1e-9);
    frame->acousticSources = v.sound->player.acousticSources();
    frame->upscaling = renderer::FitMemory{};
    frame->giRate = options.giRate;
    frame->subsurface = options.subsurface;
    frame->ultraTransmission = options.ultraTransmission;
    frame->bloom = options.bloom;
    frame->flare = options.flare;
    frame->glare = options.glare;
    frame->vignette = options.vignette;
    const rhi::SwapchainInfo info = v.device->swapchainInfo(v.swapchain);
    const platform::DisplayColorInfo display = v.window->displayColorInfo();
    const renderer::DrtPreset preset =
        info.encoding == rhi::DisplayEncoding::Sdr ? renderer::DrtPreset::Sdr : options.drt;
    renderer::FrameTarget target{.swapchain = v.swapchain,
                                 .swapchainImage = (*acquired)->texture,
                                 .extent = info.extent,
                                 .encoding = info.encoding,
                                 .displayTransform = renderer::drtPreset(
                                     preset, options.look, display.peakNits, display.primaries)};
#if KAGAMI_DEBUG_OVERLAY
    target.overlay = v.panel->build(v.renderer->stats(), v.device->timestampPeriod(),
                                    {.width = info.extent.width,
                                     .height = info.extent.height,
                                     .scale = v.window->contentScale()},
                                    platform::monotonicNanoseconds());
#endif
    if (auto rendered = v.renderer->renderFrame(*frame, target); !rendered) {
        return std::unexpected(rendered.error());
    }
#if KAGAMI_DEBUG_OVERLAY
    if (const auto text = v.panel->takeTextInputState()) {
        v.window->setTextInput(*text);
    }
#endif
    if (auto presented = v.device->present(v.swapchain); !presented) {
        return std::unexpected(presented.error());
    }
    return true;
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
        return windowFrame(v, options, sinceLastFrame);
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
        dumpSeed = parseNumber<std::uint32_t>(options.dumpSeed);
        if (!dumpSeed) {
            return makeError(ErrorCode::InvalidArgument, "bad value for --dump-denoiser");
        }
    }
    session.setGiRate(options.giRate);
    session.setPost(options.bloom, options.flare, options.glare, options.vignette);
    session.setTransport(options.subsurface, options.ultraTransmission);
    session.setLook(options.look);
    // Native RR replaces the gallery's 1x TAAU; denoiser dumps need the original path.
    if (!options.rr || dumpSeed || v.device->adapter().vendorId != 0x10deU) {
        session.setUpscaling(renderer::Taau{.renderScale = 1.0F});
    }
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
    renderer::Taau upscaling{.renderScale = mirror0::kPerfScale};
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

[[nodiscard]] Result<mirror0::Sequence> prepareSequence(const Options& options) {
    if (options.sequence.empty()) {
        return mirror0::Sequence{};
    }
    auto sequence = mirror0::loadSequence(options.sequence);
    if (sequence && !options.benchmark) {
        if (auto prepared = mirror0::prepareSequenceOutput(options.sequenceOutput); !prepared) {
            return std::unexpected(prepared.error());
        }
    }
    return sequence;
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
        auto reloaded = v.assets.reload(*v.renderer);
        if (!reloaded) {
            logWarn("hot reload: {}", reloaded.error().message);
        } else if (*reloaded != 0) {
            v.builder.invalidateHistory();
        }
        if (idleOffscreenMcp) {
            continue;
        }
        const std::uint64_t now = platform::monotonicNanoseconds();
        const std::uint64_t sinceLastFrame = now - std::exchange(last, now);
        v.world.advance(sinceLastFrame);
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
    auto sequence = prepareSequence(options);
    if (!sequence) {
        return std::unexpected(sequence.error());
    }
    auto viewer = setUp(options);
    if (!viewer) {
        return std::unexpected(viewer.error());
    }
    Viewer& v = **viewer;
    const agent_mcp::Policy policy{};
    agent_mcp::Session session({.device = v.device.get(),
                                .renderer = v.renderer.get(),
                                .world = &v.world,
                                .assets = &v.assets,
                                .builder = &v.builder,
                                .audio = v.sound ? &v.sound->player : nullptr},
                               policy);
    session.setRayReconstruction(options.rr);
    if (!options.capture.empty()) {
        return capture(v, session, options);
    }
    session.setGiRate(options.giRate);
    session.setPost(options.bloom, options.flare, options.glare, options.vignette);
    session.setTransport(options.subsurface, options.ultraTransmission);
    session.setLook(options.look);
    if (!options.sequence.empty()) {
        return mirror0::playSequence(*sequence, options.sequenceOutput, session, *v.renderer,
                                     *v.device);
    }
    return runLoop(v, session, policy, options);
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

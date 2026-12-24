// SPDX-License-Identifier: Apache-2.0
// The gray-box diorama (docs/gameplay.md §11): a small game of two levels that uses every part of
// the gameplay framework, played in a window or from recorded input.
//
//   kagami_diorama [--hdr] [--locale en|zh] [--input TRACK.json] [--validation off|core|sync|gpuav]
//                  [--quality low|medium|high|ultra] [--scale SCALE] [--perf WIDTHxHEIGHT]
//                  [--capture DIR --at SECONDS[,SECONDS...]] [--assets DIR] [--shaders DIR]
//                  [--user-dir DIR]
//
// The assets are a kagami_cook output of assets/diorama (the kagami_diorama_assets target).
// --input plays recorded input instead of the devices. --capture plays it offscreen, without
// waiting for real time, and writes the frames at the given times as DIR/<seconds>.png, at native
// resolution. --perf plays it offscreen at that output size, one tick per frame, and logs the frame
// times. The render scale falls to hold 60 frames per second unless --scale fixes it. The files of
// the user lie in the directories of the platform, or below --user-dir; without a window only
// there.
#include "arguments.hpp"
#include "frame_times.hpp"
#include "input_track.hpp"
#include "loading_screen.hpp"
#include "sound.hpp"

#include <kagami/agent_mcp/perception.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/directories.hpp>
#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/render_2d/glyph_atlas.hpp>
#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/ui_runtime.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace kagami; // NOLINT(google-build-using-namespace): application entry point.

/// Seconds of loading per frame behind the loading screen; without a window nobody waits.
constexpr double kLoadPerFrame = 0.008;
constexpr double kLoadAtOnce = std::numeric_limits<double>::infinity();
constexpr platform::Extent kCaptureExtent{1280, 720};
constexpr std::string_view kApplicationId = "dev.kagami.diorama";
/// Holds 60 frames per second: the budget of the graphics queue leaves room for the spread of the
/// frames (docs/rendering.md §7.3).
constexpr float kFrameBudgetMs = 14.25F;
/// Frames rendered before a capture, so that the temporal history has settled.
constexpr std::uint64_t kSettleTicks = 48;

struct Options {
    bool hdr = false;
    rhi::ValidationMode validation = rhi::ValidationMode::Off;
    std::string locale = "en";
    std::string input;
    std::string capture;
    std::vector<double> at; ///< Seconds, ascending.
    std::optional<platform::Extent> perf;
    renderer::QualityTier quality = renderer::QualityTier::High;
    std::optional<float> scale;
    std::string assets = KAGAMI_DIORAMA_ASSET_DIR;
    std::string shaders = KAGAMI_SHADER_DIR;
    std::string userDirectory;
};

/// Members in the order that destruction needs reversed.
struct Diorama {
    std::unique_ptr<JobSystem> jobs;
    std::unique_ptr<platform::Window> window; ///< Null for captures.
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<renderer::Renderer> renderer;
    std::unique_ptr<runtime::AssetLibrary> assets;
    std::unique_ptr<runtime::SimulationLibrary> library;
    std::unique_ptr<runtime::UiFonts> fonts;
    std::unique_ptr<render_2d::GlyphAtlas> glyphs;
    std::unique_ptr<render_2d::QuadBatcher> quads;
    std::unique_ptr<runtime::World> world;
    std::unique_ptr<runtime::FrameBuilder> builder;
    std::unique_ptr<runtime::ActionMapper> mapper;
    std::unique_ptr<runtime::UiRuntime> ui;
    std::optional<diorama::InputTrack> track;
    std::uint64_t trackTick = 0;
    app::LevelLoader levels;
    renderer::QualityTier quality = renderer::QualityTier::High;
    renderer::Upscaling upscaling = renderer::FitMemory{.frameBudgetMs = kFrameBudgetMs};
    // Of the window.
    rhi::SwapchainHandle swapchain;
    std::unique_ptr<app::LoadingScreen> loading;
    std::optional<float> progress; ///< Of the loading screen while it shows.
    std::unique_ptr<app::Sound> sound;
    std::unique_ptr<platform::Gamepads> gamepads;
    std::optional<runtime::SavedState> saved;
    bool keepPipelines = false;
    bool pipelinesReady = false;
    bool chinese = false;
};

/// Moves the value of `result` to `out`, or gives its error.
template <typename T, typename Out>
[[nodiscard]] Result<void> take(Result<T> result, Out& out) {
    if (!result) {
        return std::unexpected(result.error());
    }
    if constexpr (std::is_same_v<T, Out>) {
        out = std::move(*result);
    } else {
        out = std::make_unique<T>(std::move(*result));
    }
    return {};
}

[[nodiscard]] Result<Guid> assetNamed(const runtime::AssetLibrary& assets, std::string_view name) {
    const auto* entry = assets.manifest().findByName(name);
    if (entry == nullptr) {
        return makeError(
            ErrorCode::NotFound,
            std::format("the assets have no \"{}\"; build kagami_diorama_assets", name));
    }
    return entry->guid;
}

[[nodiscard]] Result<std::string> readText(const std::filesystem::path& path) {
    return platform::readFile(path).transform([](const std::vector<std::byte>& bytes) {
        std::string text(bytes.size(), '\0');
        std::ranges::transform(bytes, text.begin(),
                               [](std::byte byte) { return std::to_integer<char>(byte); });
        return text;
    });
}

[[nodiscard]] Result<void> openWindow(Diorama& game, const Options& options) {
    auto swapchain = game.device->createSwapchain(rhi::SwapchainDesc{
        .window = game.window->nativeHandle(),
        .extent = game.window->framebufferExtent(),
        .preferredEncoding = options.hdr ? rhi::DisplayEncoding::Hdr10 : rhi::DisplayEncoding::Sdr,
        .debugName = "diorama"});
    if (!swapchain) {
        return std::unexpected(swapchain.error());
    }
    game.swapchain = *swapchain;
    if (auto pads = platform::Gamepads::create()) {
        game.gamepads = std::move(*pads);
    } else {
        logWarn("no gamepads: {}", pads.error().message);
    }
    return take(app::LoadingScreen::create(*game.device, options.shaders), game.loading)
        .and_then([&] { return take(app::openSound(*game.jobs), game.sound); });
}

[[nodiscard]] Result<void> loadUi(Diorama& game, const Options& options) {
    const std::filesystem::path sources = KAGAMI_DIORAMA_SOURCE_DIR;
    auto map = diorama::actionMap();
    if (!map) {
        return std::unexpected(map.error());
    }
    game.mapper = std::make_unique<runtime::ActionMapper>(std::move(*map));
    if (!options.input.empty()) {
        auto track = readText(options.input).and_then([&](const std::string& json) {
            return diorama::InputTrack::parse(json, game.mapper->map());
        });
        if (!track) {
            return std::unexpected(track.error());
        }
        game.track = std::move(*track);
    }
    const auto fontSet = assetNamed(*game.assets, "ui_fonts");
    if (!fontSet) {
        return std::unexpected(fontSet.error());
    }
    if (auto fonts = take(runtime::UiFonts::load(*game.assets, *fontSet), game.fonts); !fonts) {
        return fonts;
    }
    game.glyphs = std::make_unique<render_2d::GlyphAtlas>(game.fonts->library(), *game.jobs);
    if (auto quads =
            take(render_2d::QuadBatcher::create(*game.device, options.shaders, game.glyphs.get()),
                 game.quads);
        !quads) {
        return quads;
    }
    if (auto ui = take(readText(sources / "hud.ui.json").and_then([&](const std::string& json) {
            return runtime::UiRuntime::load(json, *game.fonts, game.mapper->map());
        }),
                       game.ui);
        !ui) {
        return ui;
    }
    game.ui->loadImages(*game.assets, *game.quads);
    game.chinese = options.locale == "zh";
    game.ui->setLocale(options.locale);
    return {};
}

/// The file of the pipeline cache, or empty for none.
[[nodiscard]] std::string pipelineCachePath(const Options& options, bool windowed) {
    if (!windowed && options.userDirectory.empty()) {
        return {};
    }
    const auto user = platform::userDirectories(kApplicationId, options.userDirectory);
    if (!user) {
        logWarn("pipelines will not be kept: {}", user.error().message);
        return {};
    }
    return (user->cache / "pipelines.bin").string();
}

/// Keeps the pipelines for the next start.
void savePipelines(Diorama& game) {
    if (!game.keepPipelines) {
        return;
    }
    const rhi::PipelineCacheStats stats = game.device->pipelineCacheStats();
    logInfo("pipelines: {} built, {} of them from the cache", stats.built, stats.hits);
    if (auto saved = game.device->savePipelineCache(); !saved) {
        logWarn("{}", saved.error().message);
    }
}

[[nodiscard]] Result<std::unique_ptr<Diorama>> setUp(const Options& options) {
    auto game = std::make_unique<Diorama>();
    const bool windowed = options.capture.empty() && !options.perf;
    const std::string cache = pipelineCachePath(options, windowed);
    game->keepPipelines = !cache.empty();
    game->quality = options.quality;
    if (options.scale || !options.capture.empty()) {
        game->upscaling = renderer::Taau{.renderScale = options.scale.value_or(1.0F)};
    }
    const auto simulation = [&] -> Result<void> {
        if (auto opened = take(runtime::SimulationLibrary::open(options.assets), game->library);
            !opened) {
            return opened;
        }
        return take(
            runtime::World::create(runtime::Registry{}, game->jobs.get(), game->library.get()),
            game->world);
    };
    const auto start = [&] -> Result<void> {
        return assetNamed(*game->assets, "garden").transform([&](const Guid& scene) {
            game->levels.request({.scene = scene, .keep = {}});
        });
    };
    auto ready =
        take(JobSystem::create({}), game->jobs)
            .and_then([&] -> Result<void> {
                return windowed ? take(platform::Window::create({.title = "Kagami diorama"}),
                                       game->window)
                                : Result<void>{};
            })
            .and_then([&] {
                return take(rhi::Device::create(
                                {.applicationName = "kagami_diorama",
                                 .validation = options.validation,
                                 .presentation = windowed,
                                 .jobs = game->jobs.get(),
                                 .pipelineCachePath = cache,
                                 // The levels are small, so targets for 4K fit 8 GB cards too.
                                 .memoryBudgets = rhi::k12GbMemoryBudgets}),
                            game->device);
            })
            .and_then([&] {
                return take(
                    renderer::Renderer::create(
                        *game->device, {.shaderDirectory = options.shaders,
                                        .fogGrid = renderer::qualityFogGrid(options.quality)}),
                    game->renderer);
            })
            .and_then(
                [&] { return take(runtime::AssetLibrary::open(options.assets), game->assets); })
            .and_then(simulation)
            .and_then(
                [&] { return take(runtime::FrameBuilder::create(*game->renderer), game->builder); })
            .and_then([&] { return loadUi(*game, options); })
            .and_then([&] { return windowed ? openWindow(*game, options) : Result<void>{}; })
            .and_then(start);
    if (!ready) {
        return std::unexpected(ready.error());
    }
    return game;
}

/// The input of the next tick, which ends at `tickEndNs`.
void applyInput(Diorama& game, std::uint64_t tickEndNs) {
    const auto applied =
        game.track ? game.world->apply(runtime::SetActionState{game.track->at(game.trackTick++)})
                         .transform([](const runtime::CommandResult&) {})
                   : game.ui->applyInput(*game.world, *game.mapper, tickEndNs);
    if (!applied) {
        logWarn("input: {}", applied.error().message);
    }
}

/// The UI over the frame, from the state of the world after its last tick.
[[nodiscard]] Result<renderer::OverlayRecorder> buildUi(Diorama& game, platform::Extent extent,
                                                        double scale) {
    if (auto synced = game.ui->syncBindings(*game.world); !synced) {
        return std::unexpected(synced.error());
    }
    game.ui->layout({.width = extent.width, .height = extent.height, .scale = scale});
    game.quads->clear();
    game.ui->tree().draw(*game.quads);
    return renderer::OverlayRecorder{
        .record =
            [](void* context, rg::RenderGraph& graph, rg::TextureId target, platform::Extent size) {
                return static_cast<render_2d::QuadBatcher*>(context)->record(graph, target, size);
            },
        .context = game.quads.get()};
}

/// The keys of the application itself. False for every other event.
[[nodiscard]] bool handleKey(Diorama& game, const platform::WindowEvent& event) {
    const auto* key = std::get_if<platform::KeyEvent>(&event.payload);
    if (key == nullptr || !key->pressed) {
        return false;
    }
    if (key->key == platform::KeyCode::L) {
        game.chinese = !game.chinese;
        game.ui->setLocale(game.chinese ? "zh" : "en");
        return true;
    }
    if (key->key == platform::KeyCode::F5) {
        if (auto saved = game.world->saveState()) {
            game.saved = std::move(*saved);
        } else {
            logWarn("save: {}", saved.error().message);
        }
        return true;
    }
    if (key->key == platform::KeyCode::F9 && game.saved) {
        if (auto restored = game.world->apply(runtime::RestoreState{*game.saved}); !restored) {
            logWarn("load: {}", restored.error().message);
        }
        return true;
    }
    return false;
}

/// Routes the pending events; false when the window asked to close.
[[nodiscard]] Result<bool> pollInput(Diorama& game) {
    std::vector<platform::WindowEvent> events;
    if (auto polled = game.window->pollEvents(events); !polled) {
        return std::unexpected(polled.error());
    }
    for (const platform::WindowEvent& event : events) {
        if (std::holds_alternative<platform::CloseRequestedEvent>(event.payload)) {
            return false;
        }
        // Behind the loading screen, the old level has nothing left to click or to restore.
        if (!game.progress && !handleKey(game, event)) {
            game.ui->push(*game.mapper, event);
        }
    }
    if (game.gamepads) {
        std::vector<platform::GamepadEvent> pads;
        game.gamepads->poll(pads);
        for (const platform::GamepadEvent& event : pads) {
            game.ui->push(*game.mapper, event);
        }
    }
    return true;
}

/// Renders the world and the UI to `target`, between beginFrame() and present().
[[nodiscard]] Result<void> renderWorld(Diorama& game, renderer::FrameTarget target, double scale,
                                       std::uint64_t sinceLastFrame) {
    auto frame = game.builder->build(*game.world, *game.assets, *game.renderer);
    if (!frame) {
        return std::unexpected(frame.error());
    }
    frame->bloom = 0.04F;
    frame->vignette = 0.2F;
    frame->upscaling = game.upscaling;
    frame->giRate = renderer::qualityGiRate(game.quality);
    frame->subsurface = game.quality >= renderer::QualityTier::High;
    frame->ultraTransmission = game.quality == renderer::QualityTier::Ultra;
    frame->deltaSeconds = static_cast<float>(static_cast<double>(sinceLastFrame) * 1e-9);
    if (game.sound) {
        game.sound->player.update(*game.world, *game.assets,
                                  {frame->camera.position, frame->camera.rotation}, sinceLastFrame,
                                  &game.renderer->acoustics());
        frame->acousticSources = game.sound->player.acousticSources();
    }
    auto overlay = buildUi(game, target.extent, scale);
    if (!overlay) {
        return std::unexpected(overlay.error());
    }
    target.overlay = *overlay;
    return game.renderer->renderFrame(*frame, target);
}

/// Renders and presents one window frame.
[[nodiscard]] Result<void> windowFrame(Diorama& game, std::uint64_t sinceLastFrame) {
    if (auto begun = game.device->beginFrame(); !begun) {
        return begun;
    }
    auto acquired = game.device->acquireNextImage(game.swapchain, game.window->framebufferExtent());
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    if (!acquired->has_value()) {
        return {}; // Zero extent: nothing to present this frame.
    }
    const rhi::SwapchainInfo info = game.device->swapchainInfo(game.swapchain);
    const platform::DisplayColorInfo display = game.window->displayColorInfo();
    const renderer::DrtPreset preset = info.encoding == rhi::DisplayEncoding::Sdr
                                           ? renderer::DrtPreset::Sdr
                                           : renderer::DrtPreset::Matched;
    renderer::FrameTarget target{.swapchain = game.swapchain,
                                 .swapchainImage = (*acquired)->texture,
                                 .extent = info.extent,
                                 .encoding = info.encoding,
                                 .displayTransform =
                                     renderer::drtPreset(preset, renderer::DrtLook::Aces,
                                                         display.peakNits, display.primaries)};
    Result<void> rendered;
    if (game.progress) {
        target.scene3d = false;
        target.overlay = game.loading->build(*game.progress, info.extent);
        rendered = game.renderer->renderFrame({}, target);
    } else {
        rendered = renderWorld(game, target, game.window->contentScale(), sinceLastFrame);
    }
    if (!rendered) {
        return rendered;
    }
    return game.device->present(game.swapchain);
}

/// Loads the level that was asked for, and shows the loading screen until it and the pipelines are
/// there. The first start builds the pipelines, which takes seconds.
[[nodiscard]] Result<void> load(Diorama& game) {
    game.levels.update(*game.world, *game.assets, *game.renderer, kLoadPerFrame);
    game.progress = game.levels.progress();
    if (game.pipelinesReady) {
        return {};
    }
    const auto pipelines = game.renderer->pipelineProgress();
    if (!pipelines) {
        return std::unexpected(pipelines.error());
    }
    if (pipelines->done()) {
        game.pipelinesReady = true;
        savePipelines(game);
        return {};
    }
    game.progress =
        std::min(game.progress.value_or(1.0F),
                 static_cast<float>(pipelines->ready) / static_cast<float>(pipelines->total));
    return {};
}

[[nodiscard]] Result<void> play(Diorama& game) {
    std::uint64_t last = platform::monotonicNanoseconds();
    while (true) {
        const auto open = pollInput(game);
        if (!open) {
            return std::unexpected(open.error());
        }
        if (!*open) {
            return game.device->waitIdle();
        }
        const std::uint64_t now = platform::monotonicNanoseconds();
        const std::uint64_t sinceLastFrame = now - std::exchange(last, now);
        if (auto loaded = load(game); !loaded) {
            return loaded;
        }
        if (!game.progress) {
            game.world->advance(sinceLastFrame,
                                [&](std::uint64_t untilNow) { applyInput(game, now - untilNow); });
        }
        auto frame = game.assets->loadPrefabs(*game.renderer, *game.library).and_then([&] {
            return windowFrame(game, sinceLastFrame);
        });
        if (!frame) {
            return frame;
        }
    }
}

[[nodiscard]] Result<void> writeDisplay(const std::filesystem::path& path,
                                        const renderer::FrameReadback& frame) {
    // An SDR display word is RGBA8 in memory on the little-endian hosts that Kagami supports.
    static_assert(std::endian::native == std::endian::little);
    std::vector<std::uint8_t> rgba(frame.display.size() * sizeof(std::uint32_t));
    std::memcpy(rgba.data(), frame.display.data(), rgba.size());
    return agent_mcp::encodePng(frame.width, frame.height, rgba)
        .and_then([&](const std::vector<std::byte>& png) {
            return platform::writeFileAtomic(path, png);
        });
}

[[nodiscard]] Result<void> capture(Diorama& game, const Options& options) {
    std::error_code error;
    std::filesystem::create_directories(options.capture, error);
    if (error) {
        return makeError(ErrorCode::Io,
                         std::format("cannot create {}: {}", options.capture, error.message()));
    }
    game.levels.update(*game.world, *game.assets, *game.renderer, kLoadAtOnce);
    std::uint64_t tick = 0;
    for (const double seconds : options.at) {
        const auto last =
            static_cast<std::uint64_t>(std::llround(seconds * runtime::World::kTicksPerSecond));
        for (; tick <= last; ++tick) {
            applyInput(game, 0);
            game.world->tick();
            game.levels.update(*game.world, *game.assets, *game.renderer, kLoadAtOnce);
            if (tick + kSettleTicks < last) {
                continue;
            }
            const bool shown = tick == last;
            if (shown) {
                // Requests the glyphs that this frame is the first to show.
                if (auto ui = buildUi(game, kCaptureExtent, 1.0); !ui) {
                    return std::unexpected(ui.error());
                }
                game.glyphs->waitForGlyphs();
            }
            const renderer::FrameTarget target{.extent = kCaptureExtent,
                                               .readbacks = shown ? renderer::Readback::Display
                                                                  : renderer::Readback::None};
            auto rendered = game.assets->loadPrefabs(*game.renderer, *game.library)
                                .and_then([&] { return game.device->beginFrame(); })
                                .and_then([&] { return renderWorld(game, target, 1.0, 0); });
            if (!rendered) {
                return rendered;
            }
        }
        const auto frame = game.renderer->readback();
        if (!frame) {
            return std::unexpected(frame.error());
        }
        const auto path = std::filesystem::path(options.capture) / std::format("{}.png", seconds);
        if (auto written = writeDisplay(path, *frame); !written) {
            return written;
        }
    }
    return game.device->waitIdle();
}

/// Plays the recorded input in frames of one tick each, as fast as they come.
[[nodiscard]] Result<void> measure(Diorama& game, platform::Extent extent, std::uint64_t ticks) {
    constexpr std::uint64_t kWarmupFrames = 60;
    constexpr std::uint64_t kTickNanoseconds = 1'000'000'000 / runtime::World::kTicksPerSecond;
    if (auto opened = take(app::openSound(*game.jobs), game.sound); !opened) {
        return opened;
    }
    diorama::FrameTimes times;
    game.levels.update(*game.world, *game.assets, *game.renderer, kLoadAtOnce);
    for (std::uint64_t i = 0; i < ticks; ++i) {
        const std::uint64_t start = platform::monotonicNanoseconds();
        applyInput(game, 0);
        game.world->tick();
        const std::uint64_t ticked = platform::monotonicNanoseconds();
        game.levels.update(*game.world, *game.assets, *game.renderer, kLoadAtOnce);
        if (auto begun = game.assets->loadPrefabs(*game.renderer, *game.library).and_then([&] {
                return game.device->beginFrame();
            });
            !begun) {
            return begun;
        }
        const std::uint64_t begun = platform::monotonicNanoseconds();
        if (auto rendered = renderWorld(game, {.extent = extent}, 1.0, kTickNanoseconds);
            !rendered) {
            return rendered;
        }
        const std::uint64_t end = platform::monotonicNanoseconds();
        if (i >= kWarmupFrames) {
            times.record(game.renderer->stats(), game.device->timestampPeriod(),
                         static_cast<double>((ticked - start) + (end - begun)) * 1e-6);
        }
    }
    times.report(extent);
    return game.device->waitIdle();
}

[[nodiscard]] std::optional<platform::Extent> parseExtent(std::string_view text) {
    const std::size_t x = text.find('x');
    if (x == std::string_view::npos) {
        return std::nullopt;
    }
    const auto width = app::parseNumber<std::uint32_t>(text.substr(0, x));
    const auto height = app::parseNumber<std::uint32_t>(text.substr(x + 1));
    if (!width || !height || *width == 0 || *height == 0) {
        return std::nullopt;
    }
    return platform::Extent{*width, *height};
}

[[nodiscard]] Result<std::vector<double>> parseTimes(std::string_view text) {
    std::vector<double> times;
    for (const auto part : std::views::split(text, ',')) {
        const auto seconds = app::parseNumber<double>(std::string_view(part.begin(), part.end()));
        if (!seconds || !(*seconds >= (times.empty() ? 0.0 : times.back())) || *seconds > 3600.0) {
            return makeError(ErrorCode::InvalidArgument, "--at needs ascending seconds");
        }
        times.push_back(*seconds);
    }
    return times;
}

/// The member that the option `name` sets as it is, or null.
[[nodiscard]] std::string* textOption(Options& options, std::string_view name) {
    if (name == "--locale") {
        return &options.locale;
    }
    if (name == "--input") {
        return &options.input;
    }
    if (name == "--capture") {
        return &options.capture;
    }
    if (name == "--assets") {
        return &options.assets;
    }
    if (name == "--shaders") {
        return &options.shaders;
    }
    return name == "--user-dir" ? &options.userDirectory : nullptr;
}

[[nodiscard]] Result<Options> parseOptions(std::span<const char* const> args) {
    Options options;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view name = args[i];
        if (name == "--hdr") {
            options.hdr = true;
            continue;
        }
        if (i + 1 == args.size()) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("unknown option or missing value: {}", name));
        }
        const std::string_view value = args[++i];
        if (std::string* text = textOption(options, name)) {
            *text = value;
        } else if (const auto mode = app::parseValidation(value); name == "--validation" && mode) {
            options.validation = *mode;
        } else if (const auto tier = app::parseQuality(value); name == "--quality" && tier) {
            options.quality = *tier;
        } else if (const auto scale = app::parseNumber<float>(value);
                   name == "--scale" && scale && *scale >= 0.5F && *scale <= 1.0F) {
            options.scale = scale;
        } else if (const auto extent = parseExtent(value); name == "--perf" && extent) {
            options.perf = extent;
        } else if (name == "--at") {
            auto times = parseTimes(value);
            if (!times) {
                return std::unexpected(times.error());
            }
            options.at = std::move(*times);
        } else {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("bad option: {} {}", name, value));
        }
    }
    if (options.capture.empty() != options.at.empty()) {
        return makeError(ErrorCode::InvalidArgument, "--capture and --at need each other");
    }
    if (options.perf && (options.input.empty() || !options.capture.empty())) {
        return makeError(ErrorCode::InvalidArgument, "--perf needs --input and no --capture");
    }
    return options;
}

[[nodiscard]] Result<void> run(Diorama& game, const Options& options) {
    if (options.perf) {
        return measure(game, *options.perf, game.track ? game.track->ticks() : 0);
    }
    return options.capture.empty() ? play(game) : capture(game, options);
}

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): only std::bad_alloc can escape, which terminates.
int main(int argc, char** argv) {
    const auto options =
        parseOptions(std::span<const char* const>(argv, static_cast<std::size_t>(argc)));
    if (!options) {
        logError("{}", options.error().message);
        return 2;
    }
    const auto result =
        setUp(*options).and_then([&](const std::unique_ptr<Diorama>& game) -> Result<void> {
            return run(*game, *options).transform([&] { savePipelines(*game); });
        });
    if (!result) {
        logError("{}", result.error().message);
        return 1;
    }
    return 0;
}

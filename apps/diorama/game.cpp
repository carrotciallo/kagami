// SPDX-License-Identifier: Apache-2.0
#include "game.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <format>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::diorama {
namespace {

/// Seconds of loading per frame behind the loading screen.
constexpr double kLoadPerFrame = 0.008;
/// Holds 60 frames per second: the budget of the graphics queue leaves room for the spread of the
/// frames (docs/rendering.md §7.3).
constexpr float kFrameBudgetMs = 14.25F;
constexpr auto kMinimizedWait = std::chrono::milliseconds(16);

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
        return makeError(ErrorCode::NotFound, std::format("the assets have no \"{}\"", name));
    }
    return entry->guid;
}

[[nodiscard]] std::string textOf(std::span<const std::byte> bytes) {
    std::string text(bytes.size(), '\0');
    std::ranges::transform(bytes, text.begin(),
                           [](std::byte byte) { return std::to_integer<char>(byte); });
    return text;
}

[[nodiscard]] Result<void> openWindow(Game& game, const Setup& setup) {
    auto swapchain = game.device->createSwapchain(rhi::SwapchainDesc{
        .window = game.window->nativeHandle(),
        .extent = game.window->framebufferExtent(),
        .preferredEncoding = setup.hdr ? rhi::DisplayEncoding::Hdr10 : rhi::DisplayEncoding::Sdr,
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
    return take(app::LoadingScreen::create(*game.device, setup.shaders), game.loading)
        .and_then([&] { return take(app::openSound(*game.jobs, setup.hrtf), game.sound); });
}

[[nodiscard]] Result<void> loadUi(Game& game, const Setup& setup) {
    auto map = actionMap();
    if (!map) {
        return std::unexpected(map.error());
    }
    game.mapper = std::make_unique<runtime::ActionMapper>(std::move(*map));
    if (!setup.input.empty()) {
        auto track =
            platform::readFile(setup.input).and_then([&](const std::vector<std::byte>& json) {
                return InputTrack::parse(textOf(json), game.mapper->map());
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
            take(render_2d::QuadBatcher::create(*game.device, setup.shaders, game.glyphs.get()),
                 game.quads);
        !quads) {
        return quads;
    }
    const auto load = [&](const Guid& hud) {
        return game.assets->read(hud, runtime::cooked::AssetType::UiDocument)
            .and_then([&](const std::vector<std::byte>& json) {
                return runtime::UiRuntime::load(textOf(json), *game.fonts, game.mapper->map());
            });
    };
    if (auto ui = take(assetNamed(*game.assets, "hud").and_then(load), game.ui); !ui) {
        return ui;
    }
    game.ui->loadImages(*game.assets, *game.quads);
    game.chinese = setup.locale == "zh";
    game.ui->setLocale(setup.locale);
    return {};
}

/// The keys of the application itself. False for every other event.
[[nodiscard]] bool handleKey(Game& game, const platform::WindowEvent& event) {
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
[[nodiscard]] Result<bool> pollInput(Game& game) {
    const bool loading = game.progress.has_value();
    std::vector<platform::WindowEvent> events;
    if (auto polled = game.window->pollEvents(events); !polled) {
        return std::unexpected(polled.error());
    }
    for (const platform::WindowEvent& event : events) {
        if (std::holds_alternative<platform::CloseRequestedEvent>(event.payload)) {
            return false;
        }
        // Behind the loading screen, drop presses and pointer/text events so the old level has
        // nothing to click or restore, but keep releases, focus changes and resizes so held keys
        // clear.
        if (loading) {
            if (keepWhileLoading(event)) {
                game.ui->push(*game.mapper, event);
            }
            continue;
        }
        if (!handleKey(game, event)) {
            game.ui->push(*game.mapper, event);
        }
    }
    if (game.gamepads) {
        std::vector<platform::GamepadEvent> pads;
        game.gamepads->poll(pads);
        for (const platform::GamepadEvent& event : pads) {
            if (!loading || keepWhileLoading(event)) {
                game.ui->push(*game.mapper, event);
            }
        }
    }
    return true;
}

/// Keeps audio advancing and yields the CPU while the window has a zero extent (minimized).
void idleMinimized(Game& game, std::uint64_t sinceLastFrame) {
    if (game.sound && !game.progress) {
        const runtime::Camera& camera = game.world->camera();
        game.sound->player.update(*game.world, *game.assets, {camera.position, camera.rotation},
                                  sinceLastFrame, &game.renderer->acoustics());
    }
    std::this_thread::sleep_for(kMinimizedWait);
}

/// Renders and presents one window frame.
[[nodiscard]] Result<void> windowFrame(Game& game, std::uint64_t sinceLastFrame) {
    const platform::Extent extent = game.window->framebufferExtent();
    if (extent.width == 0 || extent.height == 0) {
        idleMinimized(game, sinceLastFrame);
        return {};
    }
    if (auto begun = game.device->beginFrame(); !begun) {
        return begun;
    }
    auto acquired = game.device->acquireNextImage(game.swapchain, extent);
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    if (!acquired->has_value()) {
        idleMinimized(game, sinceLastFrame);
        return {}; // Zero extent reported by the swapchain: nothing to present.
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
[[nodiscard]] Result<void> load(Game& game) {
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

} // namespace

Result<std::unique_ptr<Game>> open(const Setup& setup) {
    auto game = std::make_unique<Game>();
    const std::string cache =
        setup.user ? (setup.user->cache / "pipelines.bin").string() : std::string{};
    game->keepPipelines = !cache.empty();
    game->quality = setup.quality;
    game->upscaling = setup.scale ? renderer::Upscaling(renderer::Taau{.renderScale = *setup.scale})
                                  : renderer::FitMemory{.frameBudgetMs = kFrameBudgetMs};
    const auto simulation = [&] -> Result<void> {
        if (auto opened = take(runtime::SimulationLibrary::open(setup.assets), game->library);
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
                return setup.window ? take(platform::Window::create({.title = "Kagami diorama"}),
                                           game->window)
                                    : Result<void>{};
            })
            .and_then([&] {
                return take(rhi::Device::create(
                                {.applicationName = "kagami_diorama",
                                 .validation = setup.validation,
                                 .presentation = setup.window,
                                 .jobs = game->jobs.get(),
                                 .pipelineCachePath = cache,
                                 // The levels are small, so targets for 4K fit 8 GB cards too.
                                 .memoryBudgets = rhi::k12GbMemoryBudgets}),
                            game->device);
            })
            .and_then([&] {
                return take(
                    renderer::Renderer::create(
                        *game->device, {.shaderDirectory = setup.shaders,
                                        .fogGrid = renderer::qualityFogGrid(setup.quality)}),
                    game->renderer);
            })
            .and_then([&] { return take(runtime::AssetLibrary::open(setup.assets), game->assets); })
            .and_then(simulation)
            .and_then(
                [&] { return take(runtime::FrameBuilder::create(*game->renderer), game->builder); })
            .and_then([&] { return loadUi(*game, setup); })
            .and_then([&] { return setup.window ? openWindow(*game, setup) : Result<void>{}; })
            .and_then(start);
    if (!ready) {
        return std::unexpected(ready.error());
    }
    return game;
}

Result<void> play(Game& game) {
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

void applyInput(Game& game, std::uint64_t tickEndNs) {
    Result<void> applied;
    if (game.track) {
        const runtime::ActionState state = game.track->at(game.trackTick++);
        if (state != game.world->actions()) {
            applied = game.world->apply(runtime::SetActionState{state})
                          .transform([](const runtime::CommandResult&) {});
        }
    } else {
        applied = game.ui->applyInput(*game.world, *game.mapper, tickEndNs);
    }
    if (!applied) {
        logWarn("input: {}", applied.error().message);
    }
}

renderer::OverlayRecorder buildUi(Game& game, platform::Extent extent, double scale) {
    if (const auto synced = game.ui->syncBindings(*game.world); !synced) {
        if (synced.error().message != game.lastBindingError) {
            game.lastBindingError = synced.error().message;
            logWarn("ui: {}", game.lastBindingError);
        }
    } else {
        game.lastBindingError.clear();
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

Result<void> renderWorld(Game& game, renderer::FrameTarget target, double scale,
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
    target.overlay = buildUi(game, target.extent, scale);
    return game.renderer->renderFrame(*frame, target);
}

void savePipelines(Game& game) {
    if (!game.keepPipelines) {
        return;
    }
    const rhi::PipelineCacheStats stats = game.device->pipelineCacheStats();
    logInfo("pipelines: {} built, {} of them from the cache", stats.built, stats.hits);
    if (auto saved = game.device->savePipelineCache(); !saved) {
        logWarn("{}", saved.error().message);
    }
}

} // namespace kagami::diorama

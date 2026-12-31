// SPDX-License-Identifier: Apache-2.0
#include "game.hpp"

#include "play.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <iterator>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace kagami::diorama {
namespace {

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
    const auto document = [&](std::string_view name) {
        return assetNamed(*game.assets, name)
            .and_then([&](const Guid& guid) {
                return game.assets->read(guid, runtime::cooked::AssetType::UiDocument);
            })
            .transform([](const std::vector<std::byte>& json) { return textOf(json); });
    };
    auto hud = document("hud").and_then([&](const std::string& json) {
        return runtime::UiRuntime::load(json, *game.fonts, game.mapper->map());
    });
    if (auto ui = take(std::move(hud), game.ui); !ui) {
        return ui;
    }
    game.ui->setApp({.read = [&game](std::string_view key) -> runtime::UiValue {
                         return key == "hint"
                                    ? runtime::UiValue(controlsHint(*game.ui, *game.mapper))
                                    : runtime::UiValue{};
                     },
                     .write = {},
                     .call = {}});
    using enum renderer::Upscaler;
    std::vector<renderer::Upscaler> upscalers{Taau, Fsr3};
    std::ranges::copy_if(
        std::array{Dlss, DlssRr, Fsr4, Xess, Oidn}, std::back_inserter(upscalers),
        [&](renderer::Upscaler upscaler) { return game.renderer->upscalerAvailable(upscaler); });
    auto menu = document("menu").and_then([&](const std::string& json) {
        std::optional<runtime::SaveSlots> slots;
        if (setup.window && setup.user && setup.input.empty()) {
            slots.emplace(setup.user->data / "saves", std::string(kApplicationId));
        }
        return Menu::create(
            {.document = json,
             .settings = setup.settings,
             .slots = std::move(slots),
             .systemLocale = platform::userLocale(),
             .upscalers = std::move(upscalers),
             .offersFrameGeneration = setup.window && game.device->frameGenerationAvailable()},
            *game.fonts, *game.mapper);
    });
    if (!menu) {
        return std::unexpected(menu.error());
    }
    game.menu = std::move(*menu);
    for (runtime::UiRuntime* ui : {game.ui.get(), &game.menu->ui()}) {
        ui->loadImages(*game.assets, *game.quads);
        ui->setLocale(game.menu->locale());
    }
    return {};
}

} // namespace

Result<std::unique_ptr<Game>> open(const Setup& setup) {
    auto game = std::make_unique<Game>();
    const std::string cache =
        setup.user ? (setup.user->cache / "pipelines.bin").string() : std::string{};
    game->keepPipelines = !cache.empty();
    game->applied = setup.settings;
    const auto simulation = [&] -> Result<void> {
        if (auto opened = take(runtime::SimulationLibrary::open(setup.assets), game->library);
            !opened) {
            return opened;
        }
        return take(
            runtime::World::create(runtime::Registry{}, game->jobs.get(), game->library.get()),
            game->world);
    };
    auto ready =
        take(JobSystem::create({}), game->jobs)
            .and_then([&] -> Result<void> {
                return setup.window ? take(platform::Window::create(
                                               {.title = "Kagami diorama",
                                                .appId = kApplicationId,
                                                .width = setup.settings.windowSize[0],
                                                .height = setup.settings.windowSize[1]}),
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
                return take(renderer::Renderer::create(
                                *game->device,
                                {.shaderDirectory = setup.shaders,
                                 .fogGrid = renderer::qualityFogGrid(setup.settings.quality)}),
                            game->renderer);
            })
            .and_then([&] { return take(runtime::AssetLibrary::open(setup.assets), game->assets); })
            .and_then(simulation)
            .and_then(
                [&] { return take(runtime::FrameBuilder::create(*game->renderer), game->builder); })
            .and_then([&] { return loadUi(*game, setup); })
            .and_then([&] { return setup.window ? openWindow(*game, setup) : Result<void>{}; })
            .and_then([&] { return requestStart(*game, !setup.window || !setup.input.empty()); });
    if (!ready) {
        return std::unexpected(ready.error());
    }
    return game;
}

std::filesystem::path settingsFile(const platform::UserDirectories& user) {
    return user.config / "settings.json";
}

Result<void> requestStart(Game& game, bool play) {
    return assetNamed(*game.assets, "garden").transform([&](const Guid& scene) {
        game.levels.request({.scene = scene, .keep = {}});
        game.arrival = Arrival{.play = play, .save = {}};
    });
}

bool updateLevel(Game& game, double budgetSeconds) {
    return game.levels.update({.world = *game.world,
                               .assets = *game.assets,
                               .renderer = *game.renderer,
                               .builder = *game.builder,
                               .player = game.sound ? &game.sound->player : nullptr},
                              budgetSeconds);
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
    const bool open = game.menu->open();
    if (const auto synced =
            open ? game.menu->sync(*game.world) : game.ui->syncBindings(*game.world);
        !synced) {
        if (synced.error().message != game.lastBindingError) {
            game.lastBindingError = synced.error().message;
            logWarn("ui: {}", game.lastBindingError);
        }
    } else {
        game.lastBindingError.clear();
    }
    runtime::UiRuntime& ui = open ? game.menu->ui() : *game.ui;
    ui.layout({.width = extent.width, .height = extent.height, .scale = scale});
    game.quads->clear();
    ui.tree().draw(*game.quads);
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
    const renderer::QualityTier quality = game.applied.quality;
    frame->upscaling = runtime::upscalingOf(game.applied.renderScale, game.applied.frameRate,
                                            game.applied.upscaler);
    frame->giRate = renderer::qualityGiRate(quality);
    frame->subsurface = quality >= renderer::QualityTier::High;
    frame->ultraTransmission = quality == renderer::QualityTier::Ultra;
    frame->deltaSeconds = static_cast<float>(static_cast<double>(sinceLastFrame) * 1e-9);
    if (game.sound) {
        game.sound->player.update(*game.world, *game.assets,
                                  {frame->camera.position, frame->camera.rotation}, sinceLastFrame,
                                  &game.renderer->acoustics());
        frame->acousticSources = game.sound->player.acousticSources();
    }
    target.overlay = buildUi(game, target.extent, scale);
    target.paperWhiteNits = game.applied.paperWhiteNits;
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

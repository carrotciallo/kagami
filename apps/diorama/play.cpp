// SPDX-License-Identifier: Apache-2.0
// The game in its window: input, the menus and what they ask for (docs/shipping.md §10).
#include "play.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::diorama {
namespace {

/// Seconds of loading per frame behind the loading screen.
constexpr double kLoadPerFrame = 0.008;
constexpr auto kMinimizedWait = std::chrono::milliseconds(16);

[[nodiscard]] Result<void> openSwapchain(Game& game) {
    auto swapchain = game.device->createSwapchain(
        rhi::SwapchainDesc{.window = game.window->nativeHandle(),
                           .extent = game.window->framebufferExtent(),
                           .preferredEncoding = game.applied.hdr ? rhi::DisplayEncoding::Hdr10
                                                                 : rhi::DisplayEncoding::Sdr,
                           .vsync = game.applied.vsync,
                           .frameGeneration = game.applied.frameGeneration,
                           .debugName = "diorama"});
    if (!swapchain) {
        return std::unexpected(swapchain.error());
    }
    game.swapchain = *swapchain;
    return {};
}

// --- Saved games ---------------------------------------------------------------------------------

[[nodiscard]] Result<runtime::SaveFile> present(const Game& game) {
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    return game.world->saveState().transform([&](runtime::SavedState&& state) {
        const auto* level = game.assets->manifest().find(state.level);
        const std::string name{level != nullptr ? runtime::Manifest::nameOf(*level) : ""};
        return runtime::SaveFile{.about = {.level = game.menu->ui().text("level." + name),
                                           .seconds = static_cast<std::uint64_t>(game.seconds),
                                           .savedAt = std::format("{:%FT%TZ}", now)},
                                 .state = std::move(state)};
    });
}

void save(Game& game, std::string_view slot) {
    if (game.physicsStop.stopped()) {
        game.menu->report("save.failed");
        return;
    }
    if (const auto file = present(game)) {
        game.menu->save(slot, *file);
    } else {
        logError("save: {}", file.error().message);
        game.menu->report("save.failed");
    }
}

/// Before the present game ends.
void saveOnLeaving(Game& game) {
    if (std::exchange(game.playing, false)) {
        save(game, kAutoSlot);
    }
}

/// After the level that the application asked for, or one that a script did.
void arrive(Game& game) {
    const std::optional<Arrival> arrival = std::exchange(game.arrival, std::nullopt);
    if (!arrival) {
        save(game, kAutoSlot);
        return;
    }
    game.playing = arrival->play;
    game.seconds = 0.0;
    if (const auto& saved = arrival->save) {
        game.seconds = static_cast<double>(saved->about.seconds);
        if (auto restored = game.world->apply(runtime::RestoreState{saved->state}); !restored) {
            logError("load: {}", restored.error().message);
            game.playing = false;
        }
    }
    if (game.playing) {
        game.physicsStop.reset();
    }
    game.menu->show(game.playing ? MenuPage::None : MenuPage::Title);
    if (arrival->play && !game.playing) {
        game.menu->report("load.failed");
    }
}

// --- Settings ------------------------------------------------------------------------------------

/// Gives the window, the renderer and the sound what the player changed.
[[nodiscard]] Result<void> applySettings(Game& game) {
    const runtime::Settings& wanted = game.menu->settings();
    const runtime::Settings before = std::exchange(game.applied, wanted);
    if (wanted == before) {
        return {};
    }
    if (wanted.fullscreen != before.fullscreen) {
        game.window->setFullscreen(wanted.fullscreen);
    }
    if (wanted.quality != before.quality) {
        game.renderer->setFogGrid(renderer::qualityFogGrid(wanted.quality));
    }
    game.sound->player.setVolumes(wanted.volumes);
    if (wanted.locale != before.locale) {
        game.ui->setLocale(game.menu->locale());
    }
    if (wanted.hdr == before.hdr && wanted.vsync == before.vsync &&
        wanted.frameGeneration == before.frameGeneration) {
        return {};
    }
    game.device->destroySwapchain(game.swapchain);
    return openSwapchain(game);
}

void keepSettings(Game& game) {
    const runtime::Settings& wanted = game.menu->settings();
    if (game.settingsFile.empty() || wanted == game.kept) {
        return;
    }
    game.kept = wanted; // One warning is enough.
    if (const auto saved = saveSettings(game.settingsFile, wanted); !saved) {
        logWarn("the settings are not kept: {}", saved.error().message);
    }
}

// --- Frames --------------------------------------------------------------------------------------

void noteWindowSize(Game& game, const platform::ResizeEvent& size) {
    if (game.window->fullscreen() || size.width == 0 || size.height == 0) {
        return;
    }
    const auto logical = [&](std::uint32_t pixels) {
        return static_cast<std::uint32_t>(std::lround(pixels / size.scale));
    };
    game.menu->setWindowSize({logical(size.width), logical(size.height)});
}

/// Routes the pending events; false when the window asked to close.
[[nodiscard]] Result<bool> pollInput(Game& game) {
    const auto route = [&game](const auto& event) {
        if (game.progress) {
            // The old level has nothing left to click, but what is held has to be known.
            if (keepWhileLoading(event)) {
                game.ui->push(*game.mapper, event);
            }
        } else if (!game.menu->push(event)) {
            game.ui->push(*game.mapper, event);
        }
    };
    std::vector<platform::WindowEvent> events;
    if (auto polled = game.window->pollEvents(events); !polled) {
        return std::unexpected(polled.error());
    }
    for (const platform::WindowEvent& event : events) {
        if (std::holds_alternative<platform::CloseRequestedEvent>(event.payload)) {
            return false;
        }
        if (const auto* size = std::get_if<platform::ResizeEvent>(&event.payload)) {
            noteWindowSize(game, *size);
        }
        route(event);
    }
    if (game.gamepads) {
        std::vector<platform::GamepadEvent> pads;
        game.gamepads->poll(pads);
        std::ranges::for_each(pads, route);
    }
    if (game.menu->open()) {
        // No tick does it: what is held stays known, and no press waits for the game.
        (void)game.mapper->sample(platform::monotonicNanoseconds());
    }
    return true;
}

/// Does what the menu asks for; false to quit.
[[nodiscard]] Result<bool> answerMenu(Game& game) {
    const auto request = game.menu->takeRequest();
    if (!request) {
        return true;
    }
    if (std::holds_alternative<QuitGame>(*request)) {
        return false;
    }
    if (const auto* slot = std::get_if<SaveGame>(&*request)) {
        save(game, slot->slot);
        return true;
    }
    if (const auto* load = std::get_if<LoadGame>(&*request)) {
        game.levels.request({.scene = load->save.state.level, .keep = {}});
        game.arrival = Arrival{.play = true, .save = load->save};
        return true;
    }
    const bool play = std::holds_alternative<NewGame>(*request);
    if (!play) {
        saveOnLeaving(game);
    }
    return requestStart(game, play).transform([] { return true; });
}

/// Loads the level that was asked for, and shows the loading screen until it and the pipelines are
/// there. The first start builds the pipelines, which takes seconds.
[[nodiscard]] Result<void> load(Game& game) {
    if ((!game.physicsStop.stopped() || game.arrival) && updateLevel(game, kLoadPerFrame)) {
        arrive(game);
    }
    game.progress = game.levels.progress();
    if (game.arrival && !game.progress) { // The log says why.
        game.arrival.reset();
        game.menu->report("load.failed");
    }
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

/// Advances gameplay without letting the menu clear a physics stop.
void advanceGame(Game& game, std::uint64_t now, std::uint64_t sinceLastFrame) {
    if (game.progress) {
        return;
    }
    if (game.physicsStop.advance(
            *game.world, game.menu->open(), sinceLastFrame,
            [&](std::uint64_t untilNow) { applyInput(game, now - untilNow); })) {
        // Neither a script-requested level nor a save may publish the failed tick.
        (void)game.world->takeLevelRequest();
        game.playing = false;
        game.menu->show(MenuPage::Title);
        game.menu->report("physics.failed");
    }
    if (game.playing && !game.menu->open()) {
        game.seconds += static_cast<double>(sinceLastFrame) * 1e-9;
    }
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
    const renderer::DisplayTransform transform =
        renderer::drtPreset(preset, renderer::DrtLook::Aces, display.peakNits, display.primaries);
    game.device->setHdrMetadata(game.swapchain, renderer::hdrMetadata(transform));
    renderer::FrameTarget target{.swapchain = game.swapchain,
                                 .swapchainImage = (*acquired)->texture,
                                 .extent = info.extent,
                                 .encoding = info.encoding,
                                 .displayTransform = transform};
    Result<void> rendered;
    if (game.progress) {
        target.scene3d = false;
        target.overlay = game.loading->build(*game.progress, info.extent);
        rendered = game.renderer->renderFrame({}, target);
    } else {
        rendered = renderWorld(game, target, game.window->contentScale(), sinceLastFrame);
    }
    if (!rendered) {
        game.device->abandonAcquiredImage(game.swapchain);
        return rendered;
    }
    return game.device->present(game.swapchain);
}

} // namespace

Result<void> openWindow(Game& game, const Setup& setup) {
    game.kept = setup.settings;
    if (setup.user) {
        game.settingsFile = settingsFile(*setup.user);
    }
    game.window->setFullscreen(setup.settings.fullscreen && !setup.windowed);
    if (auto opened = openSwapchain(game); !opened) {
        return opened;
    }
    if (auto pads = platform::Gamepads::create()) {
        game.gamepads = std::move(*pads);
    } else {
        logWarn("no gamepads: {}", pads.error().message);
    }
    auto loading = app::LoadingScreen::create(*game.device, setup.shaders);
    if (!loading) {
        return std::unexpected(loading.error());
    }
    game.loading = std::move(*loading);
    auto sound = app::openSound(*game.jobs, setup.hrtf);
    if (!sound) {
        return std::unexpected(sound.error());
    }
    game.sound = std::move(*sound);
    game.sound->player.setVolumes(setup.settings.volumes);
    return {};
}

Result<void> play(Game& game) {
    std::uint64_t last = platform::monotonicNanoseconds();
    while (true) {
        if (auto waited = game.device->waitForInput(); !waited) {
            return waited;
        }
        const auto open = pollInput(game).and_then(
            [&](bool stay) { return stay ? answerMenu(game) : Result<bool>(false); });
        if (!open) {
            return std::unexpected(open.error());
        }
        if (!*open) {
            saveOnLeaving(game);
            keepSettings(game);
            return game.device->waitIdle();
        }
        const std::uint64_t now = platform::monotonicNanoseconds();
        const std::uint64_t sinceLastFrame = now - std::exchange(last, now);
        if (auto applied = applySettings(game); !applied) {
            return applied;
        }
        if (game.menu->page() != MenuPage::Settings && game.menu->page() != MenuPage::Controls) {
            keepSettings(game);
        }
        if (auto loaded = load(game); !loaded) {
            return loaded;
        }
        advanceGame(game, now, sinceLastFrame);
        if (auto frame = windowFrame(game, sinceLastFrame); !frame) {
            return frame;
        }
    }
}

} // namespace kagami::diorama

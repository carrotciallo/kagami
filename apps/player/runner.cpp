// SPDX-License-Identifier: Apache-2.0
#include "runner.hpp"

#include "host.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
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

namespace kagami::player {
namespace {

constexpr auto kMinimizedWait = std::chrono::milliseconds(16);
/// Frames that a new level renders before it is shown: the caches and histories of its light start
/// empty, and its first frames would show that as noise.
constexpr std::uint32_t kWarmFrames = 16;

[[nodiscard]] bool behindLoadingScreen(const Host& host) {
    return host.progress.has_value() || host.warmFrames > 0;
}

[[nodiscard]] std::string_view displaySourceName(platform::DisplayColorSource source) noexcept {
    switch (source) {
    case platform::DisplayColorSource::Default:
        return "default";
    case platform::DisplayColorSource::Wayland:
        return "wayland";
    case platform::DisplayColorSource::Dxgi:
        return "dxgi";
    }
    return "default";
}

[[nodiscard]] Result<runtime::SaveFile> currentSave(const Host& host) {
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    return host.session->world().saveState().transform([&](runtime::SavedState&& state) {
        const auto* level = host.assets->manifest().find(state.level);
        const std::string name{level != nullptr ? runtime::Manifest::nameOf(*level) : ""};
        std::string label = name;
        if (Menu* menu = host.session->menu()) {
            label = menu->ui().text("level." + name);
        }
        return runtime::SaveFile{
            .about = {.level = std::move(label),
                      .seconds = static_cast<std::uint64_t>(host.session->playSeconds()),
                      .savedAt = std::format("{:%FT%TZ}", now)},
            .state = std::move(state)};
    });
}

void saveSlot(Host& host, std::string_view slot) {
    Menu* menu = host.session->menu();
    if (menu == nullptr) {
        return;
    }
    if (host.session->physicsStopped()) {
        menu->report("save.failed");
        return;
    }
    if (const auto file = currentSave(host)) {
        menu->save(slot, *file);
    } else {
        logError("save: {}", file.error().message);
        menu->report("save.failed");
    }
}

void saveOnLeaving(Host& host) {
    if (std::exchange(host.playing, false)) {
        saveSlot(host, kAutoSlot);
    }
}

[[nodiscard]] Result<void> requestStart(Host& host, bool play,
                                        const std::optional<std::string>& selected = {}) {
    const auto scene = startScene(host.session->game(), host.assets->manifest(), selected);
    if (!scene) {
        return std::unexpected(scene.error());
    }
    host.session->requestLevel({.scene = *scene, .keep = {}});
    host.arrival = Arrival{.play = play, .save = {}};
    return {};
}

void arrive(Host& host) {
    host.warmFrames = kWarmFrames;
    const std::optional<Arrival> arrival = std::exchange(host.arrival, std::nullopt);
    if (!arrival) {
        saveSlot(host, kAutoSlot);
        return;
    }
    host.playing = arrival->play;
    host.session->setPlaySeconds(0.0);
    if (const auto& saved = arrival->save) {
        host.session->setPlaySeconds(static_cast<double>(saved->about.seconds));
        if (auto restored = host.session->world().apply(runtime::RestoreState{saved->state});
            !restored) {
            logError("load: {}", restored.error().message);
            host.playing = false;
        }
    }
    if (host.playing) {
        host.session->resetPhysicsStop();
    }
    if (Menu* menu = host.session->menu()) {
        menu->show(host.playing ? MenuPage::None : MenuPage::Title);
        if (arrival->play && !host.playing) {
            menu->report("load.failed");
        }
    }
}

[[nodiscard]] Result<void> applySettings(Host& host) {
    const Menu* menu = host.session->menu();
    if (menu == nullptr) {
        return {};
    }
    const runtime::Settings& wanted = menu->settings();
    const runtime::Settings before = std::exchange(host.applied, wanted);
    if (wanted == before) {
        return {};
    }
    if (wanted.fullscreen != before.fullscreen) {
        host.window->setFullscreen(wanted.fullscreen);
    }
    if (wanted.quality != before.quality) {
        host.renderer->setFogGrid(renderer::qualityFogGrid(wanted.quality));
    }
    if (host.sound) {
        host.sound->player.setVolumes(wanted.volumes);
    }
    if (wanted.locale != before.locale) {
        if (runtime::UiRuntime* hud = host.session->hud()) {
            hud->setLocale(menu->locale());
        }
    }
    if (wanted.hdr == before.hdr && wanted.vsync == before.vsync &&
        wanted.frameGeneration == before.frameGeneration) {
        return {};
    }
    host.device->destroySwapchain(host.swapchain);
    return openSwapchain(host, host.session->game().program);
}

void keepSettings(Host& host) {
    const Menu* menu = host.session->menu();
    if (menu == nullptr || host.settingsPath.empty()) {
        return;
    }
    const runtime::Settings& wanted = menu->settings();
    if (wanted == host.kept) {
        return;
    }
    host.kept = wanted;
    if (const auto saved = runtime::saveSettings(host.settingsPath, wanted); !saved) {
        logWarn("the settings are not kept: {}", saved.error().message);
    }
}

void noteWindowSize(Host& host, const platform::ResizeEvent& size) {
    Menu* menu = host.session->menu();
    if (menu == nullptr || host.window->fullscreen() || size.width == 0 || size.height == 0) {
        return;
    }
    const auto logical = [&](std::uint32_t pixels) {
        return static_cast<std::uint32_t>(std::lround(pixels / size.scale));
    };
    menu->setWindowSize({logical(size.width), logical(size.height)});
}

/// The game has the pointer while it is played, and gives it back to its menu and while loading.
void lockPointer(Host& host, bool loading) {
    const Menu* menu = host.session->menu();
    const bool wanted =
        host.turnsWithMouse && host.playing && !loading && (menu == nullptr || !menu->open());
    if (wanted == host.takesPointer) {
        return;
    }
    host.takesPointer = wanted;
    if (const auto locked = host.window->setPointerLocked(wanted); !locked) {
        logWarn("the mouse cannot turn the view: {}", locked.error().message);
    }
}

[[nodiscard]] Result<bool> pollInput(Host& host) {
    const bool loading = behindLoadingScreen(host);
    std::vector<platform::WindowEvent> events;
    if (auto polled = host.window->pollEvents(events); !polled) {
        return std::unexpected(polled.error());
    }
    for (const platform::WindowEvent& event : events) {
        if (std::holds_alternative<platform::CloseRequestedEvent>(event.payload)) {
            return false;
        }
        if (const auto* size = std::get_if<platform::ResizeEvent>(&event.payload)) {
            noteWindowSize(host, *size);
        }
        host.session->pushEvent(event, loading);
    }
    if (host.gamepads) {
        std::vector<platform::GamepadEvent> pads;
        host.gamepads->poll(pads);
        for (const platform::GamepadEvent& pad : pads) {
            host.session->pushEvent(pad, loading);
        }
    }
    if (const Menu* menu = host.session->menu(); menu != nullptr && menu->open()) {
        (void)host.session->mapper().sample(platform::monotonicNanoseconds());
    }
    lockPointer(host, loading);
    return true;
}

[[nodiscard]] Result<bool> answerMenu(Host& host) {
    Menu* menu = host.session->menu();
    if (menu == nullptr) {
        return true;
    }
    const auto request = menu->takeRequest();
    if (!request) {
        return true;
    }
    if (std::holds_alternative<QuitGame>(*request)) {
        return false;
    }
    if (const auto* slot = std::get_if<SaveGame>(&*request)) {
        saveSlot(host, slot->slot);
        return true;
    }
    if (const auto* load = std::get_if<LoadGame>(&*request)) {
        host.session->requestLevel({.scene = load->save.state.level, .keep = {}});
        host.arrival = Arrival{.play = true, .save = load->save};
        return true;
    }
    if (const auto* start = std::get_if<NewGame>(&*request)) {
        if (const auto queued = requestStart(host, true, start->scene); !queued) {
            logError("start: {}", queued.error().message);
            menu->report("load.failed");
        }
        return true;
    }
    saveOnLeaving(host);
    return requestStart(host, false).transform([] { return true; });
}

[[nodiscard]] Result<void> loadProgress(Host& host) {
    if ((!host.session->physicsStopped() || host.arrival) &&
        host.session->updateLevel(*host.assets, *host.renderer, *host.builder,
                                  app::kLoadPerFrame)) {
        arrive(host);
    }
    host.progress = host.session->loadingProgress();
    if (host.arrival && !host.progress) {
        host.arrival.reset();
        if (Menu* menu = host.session->menu()) {
            menu->report("load.failed");
        }
    }
    if (host.pipelinesReady) {
        return {};
    }
    const auto pipelines = host.renderer->pipelineProgress();
    if (!pipelines) {
        return std::unexpected(pipelines.error());
    }
    if (pipelines->done()) {
        host.pipelinesReady = true;
        savePipelines(host);
        return {};
    }
    host.progress =
        std::min(host.progress.value_or(1.0F),
                 static_cast<float>(pipelines->ready) / static_cast<float>(pipelines->total));
    return {};
}

void idleMinimized(Host& host, std::uint64_t sinceLastFrame) {
    if (host.sound && !host.progress) {
        const runtime::Camera& camera = host.session->world().camera();
        host.sound->player.update(host.session->world(), *host.assets,
                                  {camera.position, camera.rotation}, sinceLastFrame,
                                  &host.renderer->acoustics());
    }
    std::this_thread::sleep_for(kMinimizedWait);
}

/// Whether the GPU may run dry before the next frame, for the shortest way from input to display:
/// where the wanted frame rate has room for the CPU's `cpuNs` beside the GPU's work. Else the two
/// overlap.
void chooseWait(Host& host, std::uint64_t cpuNs) {
    std::uint64_t begin = ~std::uint64_t{0};
    std::uint64_t end = 0;
    for (const auto& pass : host.renderer->stats().passes) {
        begin = std::min(begin, pass.begin);
        end = std::max(end, pass.end);
    }
    if (end <= begin) {
        return;
    }
    const auto alone =
        static_cast<float>(((static_cast<double>(end - begin) * host.device->timestampPeriod()) +
                            static_cast<double>(cpuNs)) *
                           1e-6);
    host.aloneMs += (alone - host.aloneMs) / 16.0F;
    const float budget = 1000.0F / host.applied.frameRate;
    host.drainGpu = host.aloneMs < (host.drainGpu ? budget : 0.9F * budget);
}

[[nodiscard]] Result<void> windowFrame(Host& host, std::uint64_t sinceLastFrame) {
    const platform::Extent extent = host.window->framebufferExtent();
    if (extent.width == 0 || extent.height == 0) {
        idleMinimized(host, sinceLastFrame);
        return {};
    }
    if (auto begun = host.device->beginFrame(); !begun) {
        return begun;
    }
    auto acquired = host.device->acquireNextImage(host.swapchain, extent);
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    if (!acquired->has_value()) {
        idleMinimized(host, sinceLastFrame);
        return {};
    }
    const std::uint64_t acquiredAt = platform::monotonicNanoseconds();
    const rhi::SwapchainInfo info = host.device->swapchainInfo(host.swapchain);
    const platform::DisplayColorInfo display = host.window->displayColorInfo();
    const renderer::DrtPreset preset = info.encoding == rhi::DisplayEncoding::Sdr
                                           ? renderer::DrtPreset::Sdr
                                           : renderer::DrtPreset::Matched;
    const renderer::DisplayTransform transform =
        renderer::drtPreset(preset, renderer::DrtLook::Aces, display.peakNits, display.primaries);
    if (host.loggedEncoding != info.encoding || host.loggedDisplay != display) {
        host.loggedEncoding = info.encoding;
        host.loggedDisplay = display;
        logInfo("display: {} {}x{}, display peak {:.0f} nits (source={}), drt peak {:.0f} nits, "
                "paper white {:.0f} nits",
                rhi::toString(info.encoding), info.extent.width, info.extent.height,
                display.peakNits, displaySourceName(display.source), transform.peakNits,
                host.applied.paperWhiteNits);
    }
    host.device->setHdrMetadata(host.swapchain, renderer::hdrMetadata(transform));
    renderer::FrameTarget target{.swapchain = host.swapchain,
                                 .swapchainImage = (*acquired)->texture,
                                 .extent = info.extent,
                                 .encoding = info.encoding,
                                 .displayTransform = transform,
                                 .paperWhiteNits = host.applied.paperWhiteNits};
    Result<void> rendered;
    if (host.progress) {
        target.scene = renderer::SceneMode::None;
        target.overlay = host.loading->build(*host.progress, info.extent);
        rendered = host.renderer->renderFrame({}, target);
    } else {
        auto frame =
            host.session->buildFrame(*host.builder, *host.assets, *host.renderer, sinceLastFrame);
        if (!frame) {
            rendered = std::unexpected(frame.error());
        } else {
            const renderer::QualityTier quality = host.applied.quality;
            frame->upscaling = runtime::upscalingOf(host.applied.renderScale,
                                                    host.applied.frameRate, host.applied.upscaler);
            frame->giBlock = renderer::qualityGiBlock(quality);
            frame->subsurface = quality >= renderer::QualityTier::High;
            frame->ultraTransmission = quality == renderer::QualityTier::Ultra;
            if (host.warmFrames > 0) {
                --host.warmFrames;
                target.overlay = host.loading->build(1.0F, info.extent);
            } else {
                target.overlay = host.session->buildUi(target.extent, host.window->contentScale());
            }
            rendered = host.renderer->renderFrame(*frame, target);
        }
    }
    if (!rendered) {
        host.device->abandonAcquiredImage(host.swapchain);
        return rendered;
    }
    chooseWait(host, platform::monotonicNanoseconds() - acquiredAt);
    return host.device->present(host.swapchain);
}

[[nodiscard]] Result<bool> stepWindowed(Host& host, std::uint64_t& last) {
    if (auto waited = host.device->waitForInput(host.drainGpu); !waited) {
        return std::unexpected(waited.error());
    }
    const auto stay = pollInput(host).and_then(
        [&](bool open) { return open ? answerMenu(host) : Result<bool>(false); });
    if (!stay || !*stay) {
        return stay;
    }
    const std::uint64_t now = platform::monotonicNanoseconds();
    const std::uint64_t sinceLastFrame = now - std::exchange(last, now);
    if (auto applied = applySettings(host); !applied) {
        return std::unexpected(applied.error());
    }
    if (const Menu* menu = host.session->menu();
        menu == nullptr ||
        (menu->page() != MenuPage::Settings && menu->page() != MenuPage::Controls)) {
        keepSettings(host);
    }
    if (auto loaded = loadProgress(host); !loaded) {
        return std::unexpected(loaded.error());
    }
    if (host.session->advance(now, sinceLastFrame, behindLoadingScreen(host))) {
        host.playing = false;
        if (Menu* menu = host.session->menu()) {
            menu->show(MenuPage::Title);
            menu->report("physics.failed");
        }
    }
    if (auto frame = windowFrame(host, sinceLastFrame); !frame) {
        return std::unexpected(frame.error());
    }
    return true;
}

} // namespace

std::filesystem::path settingsFile(const platform::UserDirectories& user) {
    return user.config / "settings.json";
}

Result<void> runWindowed(const RunOptions& options) {
    auto opened = openHost(options);
    if (!opened) {
        return std::unexpected(opened.error());
    }
    Host& host = **opened;
    std::uint64_t last = platform::monotonicNanoseconds();
    while (true) {
        const auto stay = stepWindowed(host, last);
        if (!stay) {
            return std::unexpected(stay.error());
        }
        if (!*stay) {
            saveOnLeaving(host);
            keepSettings(host);
            savePipelines(host);
            return host.device->waitIdle();
        }
    }
}

} // namespace kagami::player

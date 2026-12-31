// SPDX-License-Identifier: Apache-2.0
#include "host.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <iterator>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::player {
namespace {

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

[[nodiscard]] std::string textOf(std::span<const std::byte> bytes) {
    std::string text(bytes.size(), '\0');
    std::ranges::transform(bytes, text.begin(),
                           [](std::byte byte) { return std::to_integer<char>(byte); });
    return text;
}

} // namespace

Result<void> openSwapchain(Host& host, std::string_view name) {
    auto swapchain = host.device->createSwapchain(
        rhi::SwapchainDesc{.window = host.window->nativeHandle(),
                           .extent = host.window->framebufferExtent(),
                           .preferredEncoding = host.applied.hdr ? rhi::DisplayEncoding::Hdr10
                                                                 : rhi::DisplayEncoding::Sdr,
                           .vsync = host.applied.vsync,
                           .frameGeneration = host.applied.frameGeneration,
                           .debugName = name});
    if (!swapchain) {
        return std::unexpected(swapchain.error());
    }
    host.swapchain = *swapchain;
    return {};
}

void savePipelines(Host& host) {
    if (!host.keepPipelines) {
        return;
    }
    const rhi::PipelineCacheStats stats = host.device->pipelineCacheStats();
    logInfo("pipelines: {} built, {} of them from the cache", stats.built, stats.hits);
    if (auto saved = host.device->savePipelineCache(); !saved) {
        logWarn("{}", saved.error().message);
    }
}

namespace {

[[nodiscard]] Result<void> loadHostUi(Host& host, const RunOptions& options) {
    if (options.game.fonts.empty()) {
        return {};
    }
    const auto* fontEntry = host.assets->manifest().findByName(options.game.fonts);
    if (fontEntry == nullptr) {
        return makeError(ErrorCode::NotFound,
                         std::format("the assets have no \"{}\"", options.game.fonts));
    }
    if (auto loaded = take(runtime::UiFonts::load(*host.assets, fontEntry->guid), host.fonts);
        !loaded) {
        return std::unexpected(loaded.error());
    }
    host.glyphs = std::make_unique<render_2d::GlyphAtlas>(host.fonts->library(), *host.jobs);
    return take(render_2d::QuadBatcher::create(*host.device, options.shaders, host.glyphs.get()),
                host.quads);
}

} // namespace

Result<std::unique_ptr<Host>> openHost(const RunOptions& options) {
    auto host = std::make_unique<Host>();
    const std::string cache =
        options.user ? (options.user->cache / "pipelines.bin").string() : std::string{};
    host->keepPipelines = !cache.empty();
    host->applied = options.settings;
    host->kept = options.settings;
    if (options.user) {
        host->settingsPath = settingsFile(*options.user);
    }
    auto ready =
        take(JobSystem::create({}), host->jobs)
            .and_then([&] {
                return take(platform::Window::create({.title = options.game.title,
                                                      .appId = options.game.id,
                                                      .width = options.settings.windowSize[0],
                                                      .height = options.settings.windowSize[1]}),
                            host->window);
            })
            .and_then([&] {
                return take(rhi::Device::create({.applicationName = options.game.program,
                                                 .validation = options.validation,
                                                 .presentation = true,
                                                 .jobs = host->jobs.get(),
                                                 .pipelineCachePath = cache,
                                                 .memoryBudgets = rhi::k12GbMemoryBudgets}),
                            host->device);
            })
            .and_then([&] {
                return take(renderer::Renderer::create(
                                *host->device,
                                {.shaderDirectory = options.shaders,
                                 .fogGrid = renderer::qualityFogGrid(options.settings.quality)}),
                            host->renderer);
            })
            .and_then(
                [&] { return take(runtime::AssetLibrary::open(options.assets), host->assets); })
            .and_then([&] {
                return take(runtime::SimulationLibrary::open(options.assets), host->library);
            })
            .and_then(
                [&] { return take(runtime::FrameBuilder::create(*host->renderer), host->builder); })
            .and_then([&] {
                return take(app::LoadingScreen::create(*host->device, options.shaders),
                            host->loading);
            })
            .and_then([&] { return loadHostUi(*host, options); });
    if (!ready) {
        return std::unexpected(ready.error());
    }
    host->window->setFullscreen(options.settings.fullscreen && !options.windowed);
    if (auto swapped = openSwapchain(*host, options.game.program); !swapped) {
        return std::unexpected(swapped.error());
    }
    if (auto pads = platform::Gamepads::create()) {
        host->gamepads = std::move(*pads);
    } else {
        logWarn("no gamepads: {}", pads.error().message);
    }
    if (!options.hrtf.empty()) {
        if (auto sound = app::openSound(*host->jobs, options.hrtf)) {
            host->sound = std::move(*sound);
            host->sound->player.setVolumes(options.settings.volumes);
        } else {
            return std::unexpected(sound.error());
        }
    }
    std::optional<Menu::Desc> menuDesc;
    if (!options.game.menu.empty() && host->fonts) {
        using enum renderer::Upscaler;
        std::vector<renderer::Upscaler> upscalers{Taau, Fsr3};
        std::ranges::copy_if(std::array{Dlss, DlssRr, Fsr4, Xess, Oidn},
                             std::back_inserter(upscalers), [&](renderer::Upscaler upscaler) {
                                 return host->renderer->upscalerAvailable(upscaler);
                             });
        std::optional<runtime::SaveSlots> slots;
        if (options.user && options.input.empty()) {
            slots.emplace(options.user->data / "saves", options.game.id);
        }
        menuDesc = Menu::Desc{.document = {},
                              .settings = options.settings,
                              .slots = std::move(slots),
                              .systemLocale = platform::userLocale(),
                              .upscalers = std::move(upscalers),
                              .offersFrameGeneration = host->device->frameGenerationAvailable()};
    }
    auto session = PlaySession::fromAssets({.game = options.game,
                                            .assets = host->assets.get(),
                                            .jobs = host->jobs.get(),
                                            .library = host->library.get(),
                                            .fonts = host->fonts.get(),
                                            .quads = host->quads.get(),
                                            .audio = host->sound ? &host->sound->player : nullptr,
                                            .menu = std::move(menuDesc),
                                            .loadStartImmediately = false});
    if (!session) {
        return std::unexpected(session.error());
    }
    host->session = std::move(*session);
    for (const runtime::ActionDesc& action : host->session->mapper().map().actions()) {
        host->turnsWithMouse |=
            std::ranges::any_of(action.bindings, [](const runtime::Binding& binding) {
                return std::holds_alternative<runtime::MouseMotionBinding>(binding);
            });
    }
    if (!options.input.empty()) {
        auto track =
            platform::readFile(options.input).and_then([&](const std::vector<std::byte>& bytes) {
                return InputTrack::parse(textOf(bytes), host->session->mapper().map());
            });
        if (!track) {
            return std::unexpected(track.error());
        }
        host->session->setInputTrack(*track);
    }
    const bool playImmediately = !options.input.empty() || host->session->menu() == nullptr;
    host->arrival = Arrival{.play = playImmediately, .save = {}};
    return host;
}

} // namespace kagami::player

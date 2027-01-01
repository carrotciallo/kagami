// SPDX-License-Identifier: Apache-2.0
#include "stage.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/settings.hpp>

#include <algorithm>
#include <format>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace kagami::bench {
namespace {

void stream(Play& p) {
    p.session->updateLevel(*p.machine->assets, *p.machine->renderer, p.builder,
                           std::numeric_limits<double>::infinity());
}

} // namespace

Result<void> Play::step() {
    if (auto stepped = session->stepOne(); !stepped) {
        return stepped;
    }
    stream(*this);
    for (const runtime::ScriptError& e : session->takeNewScriptErrors()) {
        logWarn("{}: script, tick {}: {}", test->name, e.tick, e.message);
    }
    ++tick;
    return {};
}

Result<void> Play::skipTo(std::int64_t to) {
    while (tick < to) {
        if (auto stepped = step(); !stepped) {
            return stepped;
        }
    }
    return {};
}

Result<void> Play::render(renderer::Accumulation accumulation, bool reset,
                          const renderer::FrameTarget& target, std::int64_t before) {
    return session->buildFrame(builder, *machine->assets, *machine->renderer, kTickNs)
        .and_then([&](renderer::FrameDesc frame) {
            const Options& options = machine->options;
            frame.camera = cameraAt(*test, tick);
            frame.previousCamera = cameraAt(*test, before);
            frame.resetHistory = reset;
            frame.accumulation = accumulation;
            if (accumulation == renderer::Accumulation::Temporal) {
                frame.upscaling =
                    runtime::upscalingOf(options.scale, options.fps, options.upscaler);
            }
            frame.giBlock = renderer::qualityGiBlock(options.quality);
            frame.subsurface = options.quality >= renderer::QualityTier::High;
            frame.ultraTransmission = options.quality == renderer::QualityTier::Ultra;
            if (target.readbacks != renderer::Readback::None) {
                // A lens is not to be judged, and would spread what is wrong.
                frame.bloom = frame.flare = frame.vignette = frame.glare = 0.0F;
            }
            return machine->renderer->renderFrame(frame, target);
        });
}

Result<Play> play(Machine& machine, const Test& test) {
    auto builder = runtime::FrameBuilder::create(*machine.renderer);
    if (!builder) {
        return std::unexpected(builder.error());
    }
    auto session = player::PlaySession::fromAssets({.game = machine.game,
                                                    .assets = machine.assets.get(),
                                                    .jobs = machine.jobs.get(),
                                                    .library = machine.library.get()});
    if (!session) {
        return std::unexpected(session.error());
    }
    const auto track = player::InputTrack::parse(test.input, (*session)->mapper().map());
    if (!track) {
        return makeError(track.error().code,
                         std::format("{}: {}", test.name, track.error().message));
    }
    (*session)->setInputTrack(*track);
    Play out{.machine = &machine,
             .test = &test,
             .session = std::move(*session),
             .builder = std::move(*builder),
             .tick = -std::int64_t{test.start}};
    while (out.session->loadingProgress()) {
        stream(out);
    }
    return out;
}

Result<std::unique_ptr<Machine>> openMachine(const Options& options, bool presentation) {
    auto machine = std::make_unique<Machine>();
    machine->options = options;
    const std::string path = options.game.empty() ? options.assets + "/game.json" : options.game;
    auto game = platform::readFile(path).and_then([](const std::vector<std::byte>& bytes) {
        std::string text(bytes.size(), '\0');
        std::ranges::transform(bytes, text.begin(),
                               [](std::byte b) { return std::to_integer<char>(b); });
        return exporter::parseGame(text);
    });
    if (!game) {
        return std::unexpected(game.error());
    }
    machine->game = std::move(*game);
    machine->game.hud.clear(); // The tests look at the world.
    auto jobs = JobSystem::create({});
    if (!jobs) {
        return std::unexpected(jobs.error());
    }
    machine->jobs = std::move(*jobs);
    auto device = rhi::Device::create({.applicationName = "kagami_bench",
                                       .validation = options.validation,
                                       .presentation = presentation,
                                       .jobs = machine->jobs.get(),
                                       .memoryBudgets = rhi::k12GbMemoryBudgets});
    if (!device) {
        return std::unexpected(device.error());
    }
    machine->device = std::move(*device);
    auto renderer = renderer::Renderer::create(
        *machine->device,
        {.shaderDirectory = options.shaders, .fogGrid = renderer::qualityFogGrid(options.quality)});
    if (!renderer) {
        return std::unexpected(renderer.error());
    }
    machine->renderer = std::move(*renderer);
    auto assets = runtime::AssetLibrary::open(options.assets);
    auto library = runtime::SimulationLibrary::open(options.assets);
    if (!assets || !library) {
        return std::unexpected(!assets ? assets.error() : library.error());
    }
    machine->assets = std::make_unique<runtime::AssetLibrary>(std::move(*assets));
    machine->library = std::make_unique<runtime::SimulationLibrary>(std::move(*library));
    return machine;
}

} // namespace kagami::bench

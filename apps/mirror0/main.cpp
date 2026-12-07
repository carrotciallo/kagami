// SPDX-License-Identifier: Apache-2.0
// Mirror-0 viewer (docs/prototype.md): the test room in a window (SDR or HDR10) or offscreen,
// optionally driven by an MCP client over stdio.
//
//   kagami_mirror0 [--offscreen] [--frames N] [--mcp] [--hdr] [--perf] [--origin-km X]
//                  [--validation off|core|sync|gpuav] [--models DIR] [--shaders DIR]
//
// --perf renders the A4 measurement scene offscreen at 1920x1080 and fails when the frame or
// memory budget is exceeded.
//
// With --mcp, stdout carries only JSON-RPC; logs go to stderr. Without a frame limit the viewer
// runs until the window closes or, offscreen, until stdin reaches end of file.

#include "fly_camera.hpp"
#include "perf.hpp"

#include <kagami/agent_mcp/session.hpp>
#include <kagami/agent_mcp/stdio.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/input.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/frame_builder.hpp>
#include <kagami/runtime/mirror_scene.hpp>

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace kagami; // NOLINT(google-build-using-namespace): application entry point.

struct Options {
    bool offscreen = false;
    bool mcp = false;
    bool hdr = false;
    bool perf = false;        ///< A4 measurement: implies --offscreen.
    std::uint64_t frames = 0; ///< 0: unlimited.
    double originKm = 0.0;
    rhi::ValidationMode validation = rhi::ValidationMode::Off;
    std::string models = KAGAMI_SAMPLE_MODEL_DIR;
    std::string shaders = KAGAMI_SHADER_DIR;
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

[[nodiscard]] Result<Options> parseOptions(std::span<const char* const> args) {
    Options options;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        const std::string_view next = i + 1 < args.size() ? args[i + 1] : std::string_view{};
        bool consumed = true;
        bool valid = true;
        if (arg == "--offscreen") {
            options.offscreen = true;
            consumed = false;
        } else if (arg == "--mcp") {
            options.mcp = true;
            consumed = false;
        } else if (arg == "--hdr") {
            options.hdr = true;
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
        } else if (arg == "--models") {
            options.models = next;
        } else if (arg == "--shaders") {
            options.shaders = next;
        } else {
            return makeError(ErrorCode::InvalidArgument, "unknown argument: " + std::string(arg));
        }
        if (!valid || (consumed && next.empty())) {
            return makeError(ErrorCode::InvalidArgument, "bad value for " + std::string(arg));
        }
        i += consumed ? 1 : 0;
    }
    return options;
}

struct Viewer {
    // Declared first so it is destroyed last: the swapchain the device releases on destruction
    // still references the window's surface.
    std::unique_ptr<platform::Window> window;
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<renderer::Renderer> renderer;
    runtime::AssetLibrary assets;
    runtime::World world;
    runtime::FrameBuilder builder;
    rhi::SwapchainHandle swapchain;
    mirror0::FlyCamera fly;
};

[[nodiscard]] Result<void> attachWindow(Viewer& v, const Options& options);

[[nodiscard]] Result<std::unique_ptr<Viewer>> setUp(const Options& options) {
    auto device = rhi::Device::create(rhi::DeviceDesc{.applicationName = "kagami_mirror0",
                                                      .validation = options.validation,
                                                      .presentation = !options.offscreen});
    if (!device) {
        return std::unexpected(device.error());
    }
    auto renderer = renderer::Renderer::create(**device, {.shaderDirectory = options.shaders});
    if (!renderer) {
        return std::unexpected(renderer.error());
    }
    runtime::AssetLibrary assets;
    const Vec3d origin{options.originKm * 1000.0, 0.0, 0.0};
    auto scene = runtime::loadMirrorScene(**renderer, assets,
                                          {.modelDirectory = options.models, .origin = origin});
    if (!scene) {
        return std::unexpected(scene.error());
    }
    if (options.perf) {
        if (auto added = mirror0::addPerfField(**renderer, assets, *scene, origin); !added) {
            return std::unexpected(added.error());
        }
    }
    auto builder = runtime::FrameBuilder::create(**renderer);
    if (!builder) {
        return std::unexpected(builder.error());
    }
    auto viewer = std::make_unique<Viewer>(Viewer{.device = std::move(*device),
                                                  .renderer = std::move(*renderer),
                                                  .assets = std::move(assets),
                                                  .world = runtime::World(std::move(*scene)),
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
    auto swapchain = v.device->createSwapchain(rhi::SwapchainDesc{
        .window = v.window->nativeHandle(),
        .extent = v.window->framebufferExtent(),
        .preferredEncoding = options.hdr ? rhi::DisplayEncoding::Hdr10 : rhi::DisplayEncoding::Sdr,
        .debugName = "mirror0"});
    if (!swapchain) {
        return std::unexpected(swapchain.error());
    }
    v.swapchain = *swapchain;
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
[[nodiscard]] Result<bool> windowFrame(Viewer& v) {
    std::vector<platform::WindowEvent> events;
    if (auto polled = v.window->pollEvents(events); !polled) {
        return std::unexpected(polled.error());
    }
    for (const platform::WindowEvent& event : events) {
        if (std::holds_alternative<platform::CloseRequestedEvent>(event.payload)) {
            return false;
        }
        v.fly.handle(event);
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
    v.fly.apply(v.world.state().camera, *frame, platform::monotonicNanoseconds());
    const rhi::SwapchainInfo info = v.device->swapchainInfo(v.swapchain);
    const renderer::FrameTarget target{.swapchain = v.swapchain,
                                       .swapchainImage = (*acquired)->texture,
                                       .extent = info.extent,
                                       .encoding = info.encoding};
    if (auto rendered = v.renderer->renderFrame(*frame, target); !rendered) {
        return std::unexpected(rendered.error());
    }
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
                                      mirror0::PerfRecorder& perf, const Options& options) {
    if (v.window) {
        return windowFrame(v);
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

[[nodiscard]] Result<void> run(const Options& options) {
    auto viewer = setUp(options);
    if (!viewer) {
        return std::unexpected(viewer.error());
    }
    Viewer& v = **viewer;
    agent_mcp::Session session({.device = v.device.get(),
                                .renderer = v.renderer.get(),
                                .world = &v.world,
                                .assets = &v.assets,
                                .builder = &v.builder});
    if (options.offscreen && options.frames == 0 && !options.mcp) {
        return makeError(ErrorCode::InvalidArgument, "--offscreen needs --frames or --mcp");
    }
    std::optional<agent_mcp::StdioTransport> transport;
    if (options.mcp) {
        transport.emplace();
    }
    mirror0::PerfRecorder perf;
    if (options.perf) {
        session.setExtent(mirror0::kPerfExtent);
    }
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
        if (idleOffscreenMcp) {
            continue;
        }
        const std::uint64_t now = platform::monotonicNanoseconds();
        v.world.advance(now - last);
        last = now;
        auto cont = renderStep(v, session, perf, options);
        if (!cont) {
            return std::unexpected(cont.error());
        }
        if (!*cont) {
            break;
        }
    }
    if (auto idle = v.device->waitIdle(); !idle || !options.perf) {
        return idle;
    }
    return perf.report(v.renderer->stats());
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

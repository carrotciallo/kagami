// SPDX-License-Identifier: Apache-2.0
// Swapchain stress on Wayland (roadmap Phase 2): repeated window create/destroy, swapchain
// recreation across extent changes and a zero-extent (minimized) frame, clear-and-present, the
// HDR10 request falling back to SDR when the surface lacks HDR10_ST2084, and injected rebuild
// failures (#96 A27). ctest runs it on a private headless Weston
// (tests/support/headless_wayland.sh), never the developer's session.
//
// A headless compositor never resizes a window by itself, so resizes are driven by the client
// extent passed to acquireNextImage(), which is how Wayland surfaces are sized (currentExtent is
// undefined there). Compositor-initiated configure sizes are covered by the platform suite.

#include "gpu_test_support.hpp"

#include <kagami/platform/window.hpp>
#include <kagami/render_graph/render_graph.hpp>
#include <kagami/rhi/device.hpp>

#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rhi = kagami::rhi;
namespace platform = kagami::platform;
namespace rg = kagami::rg;
namespace test = kagami::test;

namespace {

std::unique_ptr<platform::Window> createWindow(std::uint32_t width, std::uint32_t height) {
    auto window =
        platform::Window::create(platform::WindowDesc{.title = "kagami rhi swapchain test",
                                                      .width = width,
                                                      .height = height,
                                                      .backend = platform::WindowBackend::Wayland});
    if (!window) {
        FAIL("Window::create failed: " << window.error().message);
    }
    return std::move(*window);
}

// The native surface must outlive the Vulkan swapchain even when a doctest assertion unwinds.
class SwapchainCleanup {
public:
    SwapchainCleanup(rhi::Device& device, rhi::SwapchainHandle handle)
        : device_(device), handle_(handle) {}
    ~SwapchainCleanup() { reset(); }
    SwapchainCleanup(const SwapchainCleanup&) = delete;
    SwapchainCleanup& operator=(const SwapchainCleanup&) = delete;
    SwapchainCleanup(SwapchainCleanup&&) = delete;
    SwapchainCleanup& operator=(SwapchainCleanup&&) = delete;

    void reset() {
        device_.destroySwapchain(handle_);
        handle_ = {};
    }

private:
    rhi::Device& device_;
    rhi::SwapchainHandle handle_;
};

/// Acquires, clears and presents one frame. Returns false for a zero-extent (skipped) frame.
bool presentFrame(rhi::Device& device, rg::RenderGraph& graph, platform::Window& window,
                  rhi::SwapchainHandle swapchain, platform::Extent extent, float shade) {
    test::unwrap(device.waitForInput(), "waitForInput");
    std::vector<platform::WindowEvent> events;
    test::unwrap(window.pollEvents(events), "pollEvents");
    test::unwrap(device.beginFrame(), "beginFrame");
    auto acquired = device.acquireNextImage(swapchain, extent);
    test::unwrap(acquired, "acquireNextImage");
    if (!acquired->has_value()) {
        return false;
    }
    const rhi::TextureHandle image = (*acquired)->texture;
    CHECK((device.swapchainInfo(swapchain).extent == extent));

    graph.reset();
    auto target = graph.importSwapchainImage(swapchain, image);
    auto pass =
        graph.addPass("clear", rhi::QueueType::Graphics, [target, shade](rg::PassContext& context) {
            const std::array colors{
                rhi::ColorAttachment{.texture = context.texture(target),
                                     .clearColor = {shade, 0.2F, 1.0F - shade, 1.0F}}};
            context.commands().beginRendering(rhi::RenderingDesc{.colors = colors});
            context.commands().endRendering();
        });
    target = pass.write(target, rg::Access::ColorAttachmentWrite);
    graph.exportTexture(target, rg::ResourceState{.access = rg::Access::Present});
    test::unwrap(graph.execute(), "execute");
    test::unwrap(device.present(swapchain), "present");
    return true;
}

} // namespace

TEST_CASE("swapchain survives extent changes, minimize and window recreation") {
    auto device = test::createDevice(rhi::DeviceDesc{.presentation = true});
    rg::RenderGraph graph(device.get());
    constexpr std::array<platform::Extent, 6> kExtents{{
        {.width = 640, .height = 480},
        {.width = 320, .height = 240},
        {.width = 0, .height = 0}, // minimized: no image is acquired
        {.width = 801, .height = 603},
        {.width = 64, .height = 64},
        {.width = 640, .height = 480},
    }};
    constexpr int kWindows = 3;
    constexpr int kFramesPerExtent = 4;
    for (int w = 0; w < kWindows; ++w) {
        auto window = createWindow(640, 480);
        auto swapchain =
            device->createSwapchain(rhi::SwapchainDesc{.window = window->nativeHandle(),
                                                       .extent = {.width = 640, .height = 480},
                                                       .vsync = w % 2 == 0,
                                                       .debugName = "stress_swapchain"});
        SwapchainCleanup cleanup(*device, swapchain.value_or(rhi::SwapchainHandle{}));
        test::unwrap(swapchain, "createSwapchain");
        CHECK((device->swapchainInfo(*swapchain).encoding == rhi::DisplayEncoding::Sdr));
        int presented = 0;
        for (const platform::Extent extent : kExtents) {
            for (int frame = 0; frame < kFramesPerExtent; ++frame) {
                const float shade = static_cast<float>(frame) / kFramesPerExtent;
                presented +=
                    presentFrame(*device, graph, *window, *swapchain, extent, shade) ? 1 : 0;
            }
        }
        CHECK(presented == kFramesPerExtent * (static_cast<int>(kExtents.size()) - 1));
        cleanup.reset();
        window.reset();
        test::requireCleanValidation(*device);
    }
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("a forced scRGB swapchain is created where the surface offers it") {
    auto device = test::createDevice(rhi::DeviceDesc{.presentation = true});
    rg::RenderGraph graph(device.get());
    auto window = createWindow(256, 256);
    auto swapchain =
        device->createSwapchain(rhi::SwapchainDesc{.window = window->nativeHandle(),
                                                   .extent = {.width = 256, .height = 256},
                                                   .preferredEncoding = rhi::DisplayEncoding::Scrgb,
                                                   .forceEncoding = true});
    if (!swapchain) {
        // Skipped: headless Weston and most SDR compositors expose only SRGB_NONLINEAR.
        CHECK((swapchain.error().code == kagami::ErrorCode::Unsupported));
        const std::string skipped = "scRGB swapchain skipped: " + swapchain.error().message;
        MESSAGE(skipped);
        return;
    }
    SwapchainCleanup cleanup(*device, *swapchain);
    const rhi::SwapchainInfo info = device->swapchainInfo(*swapchain);
    CHECK((info.encoding == rhi::DisplayEncoding::Scrgb));
    CHECK((info.format == rhi::Format::Rgba16Float));
    for (int frame = 0; frame < 3; ++frame) {
        CHECK(
            presentFrame(*device, graph, *window, *swapchain, {.width = 256, .height = 256}, 0.5F));
    }
    cleanup.reset();
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("an HDR10 request resolves to a supported encoding") {
    auto device = test::createDevice(rhi::DeviceDesc{.presentation = true});
    rg::RenderGraph graph(device.get());
    auto window = createWindow(256, 256);
    auto swapchain = device->createSwapchain(
        rhi::SwapchainDesc{.window = window->nativeHandle(),
                           .extent = {.width = 256, .height = 256},
                           .preferredEncoding = rhi::DisplayEncoding::Hdr10});
    test::unwrap(swapchain, "createSwapchain");
    SwapchainCleanup cleanup(*device, *swapchain);
    const rhi::SwapchainInfo info = device->swapchainInfo(*swapchain);
    if (info.encoding == rhi::DisplayEncoding::Hdr10) {
        CHECK((info.format == rhi::Format::A2b10g10r10Unorm));
    } else if (info.encoding == rhi::DisplayEncoding::Scrgb) {
        CHECK((info.format == rhi::Format::Rgba16Float));
    } else {
        // Headless Weston exposes only SRGB_NONLINEAR: the request falls back to SDR.
        CHECK((info.format == rhi::Format::A2b10g10r10Unorm ||
               info.format == rhi::Format::Bgra8Unorm || info.format == rhi::Format::Rgba8Unorm));
    }
    const std::string resolved =
        std::string("HDR10 request resolved to ") + std::string(rhi::toString(info.encoding));
    MESSAGE(resolved);
    // Allowed with every encoding and without the extension; a rebuilt chain takes it over.
    device->setHdrMetadata(*swapchain, {.maxLuminance = 600.0F, .maxContentLightLevel = 600.0F});
    for (const std::uint32_t width : {256U, 256U, 320U}) {
        CHECK(presentFrame(*device, graph, *window, *swapchain, {.width = width, .height = 256},
                           0.5F));
    }
    cleanup.reset();
    window.reset();
    test::requireCleanValidation(*device);
}

TEST_CASE("A27: a failed swapchain rebuild stays out of the acquire path") {
    auto device = test::createDevice(rhi::DeviceDesc{.presentation = true});
    rg::RenderGraph graph(device.get());
    auto window = createWindow(256, 256);
    auto swapchain =
        device->createSwapchain(rhi::SwapchainDesc{.window = window->nativeHandle(),
                                                   .extent = {.width = 256, .height = 256},
                                                   .debugName = "fault_swapchain"});
    test::unwrap(swapchain, "createSwapchain");
    SwapchainCleanup cleanup(*device, *swapchain);
    platform::Extent extent{.width = 256, .height = 256};
    CHECK(presentFrame(*device, graph, *window, *swapchain, extent, 0.5F));
    constexpr std::array kFaults{rhi::SwapchainFault::CreateChain,
                                 rhi::SwapchainFault::AfterFirstImage,
                                 rhi::SwapchainFault::BeforeLastSemaphore};
    for (const rhi::SwapchainFault fault : kFaults) {
        CAPTURE(static_cast<int>(fault));
        // A size-only resize: the chain itself is not out of date.
        extent.width += 32;
        device->injectSwapchainFault(*swapchain, fault);
        test::unwrap(device->beginFrame(), "beginFrame");
        const auto failed = device->acquireNextImage(*swapchain, extent);
        REQUIRE_FALSE(failed.has_value());
        CHECK((failed.error().code == kagami::ErrorCode::OutOfMemory));
        // The caller retries the same extent: it must rebuild rather than acquire from the
        // partial chain.
        for (int frame = 0; frame < 3; ++frame) {
            CHECK(presentFrame(*device, graph, *window, *swapchain, extent, 0.25F));
        }
        CHECK(device->swapchainInfo(*swapchain).imageCount >= 2);
        test::requireCleanValidation(*device);
    }
    cleanup.reset();
    window.reset();
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("#453: abandoning an acquired image rebuilds cleanly across frames in flight") {
    auto device = test::createDevice(rhi::DeviceDesc{.presentation = true});
    rg::RenderGraph graph(device.get());
    auto window = createWindow(256, 256);
    auto swapchain =
        device->createSwapchain(rhi::SwapchainDesc{.window = window->nativeHandle(),
                                                   .extent = {.width = 256, .height = 256},
                                                   .debugName = "abandon_swapchain"});
    test::unwrap(swapchain, "createSwapchain");
    SwapchainCleanup cleanup(*device, *swapchain);
    const platform::Extent extent{.width = 256, .height = 256};
    CHECK(presentFrame(*device, graph, *window, *swapchain, extent, 0.25F));

    test::unwrap(device->beginFrame(), "beginFrame(abandon)");
    const auto acquired = device->acquireNextImage(*swapchain, extent);
    test::unwrap(acquired, "acquireNextImage(abandon)");
    REQUIRE(acquired->has_value());
    device->abandonAcquiredImage(*swapchain);

    for (std::size_t frame = 0; frame < rhi::kFramesInFlight + 2; ++frame) {
        CHECK(presentFrame(*device, graph, *window, *swapchain, extent, 0.5F));
    }
    cleanup.reset();
    window.reset();
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

int main(int argc, const char* const* argv) {
    // `--probe-only` runs before the headless compositor is started, so hosts without a usable
    // device skip (77) without needing a compositor that can start its GL renderer.
    const std::span<const char* const> args(argv, static_cast<std::size_t>(argc));
    if (args.size() > 1 && std::string_view(args[1]) == "--probe-only") {
        return test::probeDevice(true);
    }
    if (test::environmentValue("WAYLAND_DISPLAY").empty()) {
        std::cout << "SKIPPED: WAYLAND_DISPLAY is not set\n";
        return test::kSkipExitCode;
    }
    if (const int probe = test::probeDevice(true); probe != 0) {
        return probe;
    }
    doctest::Context context(argc, argv);
    return context.run();
}

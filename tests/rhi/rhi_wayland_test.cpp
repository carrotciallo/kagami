// SPDX-License-Identifier: Apache-2.0
// Swapchain stress on Wayland (roadmap Phase 2): repeated window create/destroy, swapchain
// recreation across extent changes and a zero-extent (minimized) frame, clear-and-present, and
// the HDR10 request falling back to SDR when the surface lacks HDR10_ST2084. ctest runs it on a
// private headless Weston (tests/support/headless_wayland.sh), never the developer's session.
//
// A headless compositor never resizes a window by itself, so resizes are driven by the client
// extent passed to acquireNextImage(), which is how Wayland surfaces are sized (currentExtent is
// undefined there). Compositor-initiated configure sizes are covered by the platform suite.

#include "gpu_test_support.hpp"

#include <kagami/platform/window.hpp>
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
namespace test = kagami::test;
using rhi::Access;
using rhi::PipelineStage;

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

/// Acquires, clears and presents one frame. Returns false for a zero-extent (skipped) frame.
bool presentFrame(rhi::Device& device, platform::Window& window, rhi::SwapchainHandle swapchain,
                  platform::Extent extent, float shade) {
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

    auto list = device.beginCommandList(rhi::QueueType::Graphics);
    test::unwrap(list, "beginCommandList");
    const rhi::TextureBarrier toAttachment{
        .texture = image,
        .src = {PipelineStage::ColorAttachmentOutput, Access::None},
        .dst = {PipelineStage::ColorAttachmentOutput, Access::ColorAttachmentWrite},
        .oldLayout = rhi::TextureLayout::Undefined,
        .newLayout = rhi::TextureLayout::ColorAttachment};
    list->barrier({}, {}, std::span(&toAttachment, 1));
    const std::array colors{
        rhi::ColorAttachment{.texture = image, .clearColor = {shade, 0.2F, 1.0F - shade, 1.0F}}};
    list->beginPass("clear");
    list->beginRendering(rhi::RenderingDesc{.colors = colors});
    list->endRendering();
    list->endPass();
    const rhi::TextureBarrier toPresent{
        .texture = image,
        .src = {PipelineStage::ColorAttachmentOutput, Access::ColorAttachmentWrite},
        .dst = {PipelineStage::None, Access::None},
        .oldLayout = rhi::TextureLayout::ColorAttachment,
        .newLayout = rhi::TextureLayout::Present};
    list->barrier({}, {}, std::span(&toPresent, 1));
    const rhi::CommandList recorded = *list;
    test::unwrap(device.submit(rhi::SubmitDesc{.queue = rhi::QueueType::Graphics,
                                               .commandLists = std::span(&recorded, 1),
                                               .swapchain = swapchain}),
                 "submit");
    test::unwrap(device.present(swapchain), "present");
    return true;
}

} // namespace

TEST_CASE("swapchain survives extent changes, minimize and window recreation") {
    auto device = test::createDevice(rhi::DeviceDesc{.presentation = true});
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
        test::unwrap(swapchain, "createSwapchain");
        CHECK((device->swapchainInfo(*swapchain).encoding == rhi::DisplayEncoding::Sdr));
        int presented = 0;
        for (const platform::Extent extent : kExtents) {
            for (int frame = 0; frame < kFramesPerExtent; ++frame) {
                const float shade = static_cast<float>(frame) / kFramesPerExtent;
                presented += presentFrame(*device, *window, *swapchain, extent, shade) ? 1 : 0;
            }
        }
        CHECK(presented == kFramesPerExtent * (static_cast<int>(kExtents.size()) - 1));
        device->destroySwapchain(*swapchain);
        window.reset();
        test::requireCleanValidation(*device);
    }
    test::unwrap(device->waitIdle(), "waitIdle");
    test::requireCleanValidation(*device);
}

TEST_CASE("an HDR10 request resolves to a supported encoding") {
    auto device = test::createDevice(rhi::DeviceDesc{.presentation = true});
    auto window = createWindow(256, 256);
    auto swapchain = device->createSwapchain(
        rhi::SwapchainDesc{.window = window->nativeHandle(),
                           .extent = {.width = 256, .height = 256},
                           .preferredEncoding = rhi::DisplayEncoding::Hdr10});
    test::unwrap(swapchain, "createSwapchain");
    const rhi::SwapchainInfo info = device->swapchainInfo(*swapchain);
    if (info.encoding == rhi::DisplayEncoding::Hdr10) {
        CHECK((info.format == rhi::Format::A2b10g10r10Unorm));
        if (device->optionalFeatures().hdrMetadata) {
            test::unwrap(device->setHdrMetadata(*swapchain, rhi::HdrMetadata{}), "setHdrMetadata");
        }
    } else {
        // Headless Weston exposes only SRGB_NONLINEAR: the request falls back to SDR.
        CHECK((info.format == rhi::Format::A2b10g10r10Unorm ||
               info.format == rhi::Format::Bgra8Unorm || info.format == rhi::Format::Rgba8Unorm));
    }
    const std::string resolved = std::string("HDR10 request resolved to ") +
                                 (info.encoding == rhi::DisplayEncoding::Hdr10 ? "HDR10" : "SDR");
    MESSAGE(resolved);
    for (int frame = 0; frame < 3; ++frame) {
        CHECK(presentFrame(*device, *window, *swapchain, {.width = 256, .height = 256}, 0.5F));
    }
    device->destroySwapchain(*swapchain);
    window.reset();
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

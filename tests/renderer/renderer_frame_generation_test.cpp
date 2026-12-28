// SPDX-License-Identifier: Apache-2.0
// Generated frames (docs/rendering.md §7.10): a moving object lies halfway in between, the UI over
// it does not move, and menu-only frames and rebuilds pass between them. Opens a window, so it runs
// only on request: KAGAMI_REQUIRE_FRAME_GENERATION=1.

#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"

#include <kagami/platform/window.hpp>
#include <kagami/render_2d/quad_batcher.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

using render_2d::QuadBatcher;

constexpr platform::Extent kExtent{.width = 960, .height = 512};
constexpr std::uint64_t kBytesPerPixel = 4;
constexpr float kStep = 0.16F; ///< Of the moving box per frame, meters: 15 pixels.

struct Rect {
    std::uint32_t x, y, width, height;
};
constexpr Rect kOpaque{380, 160, 200, 120};
constexpr Rect kTranslucent{380, 20, 200, 60}; ///< Over the static background only.

/// The two frames of one present(), RGBA8.
struct Pair {
    std::vector<std::uint8_t> generated;
    std::vector<std::uint8_t> rendered;
};

[[nodiscard]] std::vector<std::uint8_t> toRgba8(std::span<const std::byte> bytes,
                                                rhi::Format format) {
    std::vector<std::uint32_t> words(bytes.size() / kBytesPerPixel);
    std::memcpy(words.data(), bytes.data(), bytes.size());
    std::vector<std::uint8_t> out;
    out.reserve(bytes.size());
    for (const std::uint32_t word : words) {
        const auto channel = [&](unsigned shift, unsigned drop) {
            return static_cast<std::uint8_t>((word >> (shift + drop)) & 0xFFU);
        };
        if (format == rhi::Format::A2b10g10r10Unorm) {
            out.insert(out.end(), {channel(0, 2), channel(10, 2), channel(20, 2), 255});
        } else if (format == rhi::Format::Bgra8Unorm) {
            out.insert(out.end(), {channel(16, 0), channel(8, 0), channel(0, 0), 255});
        } else {
            out.insert(out.end(), {channel(0, 0), channel(8, 0), channel(16, 0), 255});
        }
    }
    return out;
}

/// The mean column of the red box, below the UI.
[[nodiscard]] double boxCenter(const std::vector<std::uint8_t>& image) {
    double sum = 0.0;
    double count = 0.0;
    for (std::uint32_t y = 300; y < 340; ++y) {
        for (std::uint32_t x = 0; x < kExtent.width; ++x) {
            const std::size_t p = ((std::size_t{y} * kExtent.width) + x) * 4;
            if (image[p] > image[p + 1] + 30) {
                sum += x;
                count += 1.0;
            }
        }
    }
    REQUIRE(count > 0.0);
    return sum / count;
}

[[nodiscard]] std::vector<std::uint8_t> crop(const std::vector<std::uint8_t>& image, Rect r) {
    std::vector<std::uint8_t> out;
    for (std::uint32_t y = r.y; y < r.y + r.height; ++y) {
        const auto row = image.begin() +
                         static_cast<std::ptrdiff_t>(((std::size_t{y} * kExtent.width) + r.x) * 4);
        out.insert(out.end(), row, row + (static_cast<std::ptrdiff_t>(r.width) * 4));
    }
    return out;
}

/// A window with a scene that a red box crosses under two panels of UI.
struct Stage {
    explicit Stage(rhi::DisplayEncoding encoding)
        : f({.presentation = true}),
          window(value(platform::Window::create({.title = "kagami frame generation test",
                                                 .width = kExtent.width,
                                                 .height = kExtent.height}),
                       "Window::create")),
          ui(value(QuadBatcher::create(*f.device, KAGAMI_SHADER_DIR), "QuadBatcher::create")),
          swapchain(value(f.device->createSwapchain({.window = window->nativeHandle(),
                                                     .extent = kExtent,
                                                     .preferredEncoding = encoding,
                                                     .frameGeneration = true}),
                          "createSwapchain")) {
        const auto panel = [&](Rect r, std::uint32_t color) {
            ui->solid({static_cast<float>(r.x), static_cast<float>(r.y),
                       static_cast<float>(r.width), static_cast<float>(r.height)},
                      color);
        };
        panel(kOpaque, 0xF0F0F0FF);
        for (std::uint32_t i = 0; i < 10; ++i) { // Something that warping would show.
            panel({kOpaque.x + (i * 20) + 4, kOpaque.y + 10, 3, kOpaque.height - 20}, 0x101010FF);
        }
        panel(kTranslucent, 0xFFFFFF80);

        const auto box = f.addMesh(makeBox());
        const auto add = [&](std::array<float, 3> emission, renderer::Placement place) {
            const auto material =
                f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = emission});
            instances.push_back(
                {.mesh = box, .material = material, .current = place, .previous = place});
        };
        add({1.5F, 0.02F, 0.02F}, placeAt({-3.0, -0.5, 0.0}, {0.8F, 2.0F, 0.2F}));
        for (int i = 0; i < 24; ++i) {
            add({0.02F, 0.1F + (0.02F * static_cast<float>(i % 7)), 0.3F},
                placeAt({(i - 11.5) * 0.55, ((i % 3) - 1) * 1.6, -2.0}, {0.3F, 0.9F, 0.2F}));
        }
    }
    ~Stage() {
        unwrap(f.device->waitIdle(), "waitIdle");
        f.device->destroySwapchain(swapchain);
    }
    Stage(const Stage&) = delete;
    Stage& operator=(const Stage&) = delete;
    Stage(Stage&&) = delete;
    Stage& operator=(Stage&&) = delete;

    /// Presents one frame, with the scene unless `menu`.
    void present(bool menu = false) {
        unwrap(f.device->waitForInput(), "waitForInput");
        std::vector<platform::WindowEvent> events;
        unwrap(window->pollEvents(events), "pollEvents");
        unwrap(f.device->beginFrame(), "beginFrame");
        const auto acquired =
            value(f.device->acquireNextImage(swapchain, kExtent), "acquireNextImage");
        REQUIRE(acquired.has_value());
        const auto image = acquired.value_or(rhi::AcquiredImage{});
        renderer::InstanceDesc& box = instances.front();
        box.previous = box.current;
        box.current.position.x += kStep;
        const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 5.0});
        const rhi::SwapchainInfo info = f.device->swapchainInfo(swapchain);
        unwrap(f.renderer->renderFrame(
                   {.camera = camera,
                    .previousCamera = camera,
                    .instances = instances,
                    .directLighting = false,
                    .indirectLighting = false,
                    .resetHistory = frame == 0,
                    .frameIndex = frame},
                   {.swapchain = swapchain,
                    .swapchainImage = image.texture,
                    .extent = info.extent,
                    .encoding = info.encoding,
                    .overlay =
                        renderer::OverlayRecorder{
                            .record =
                                [](void* context, rg::RenderGraph& graph, rg::TextureId target,
                                   platform::Extent extent) {
                                    return static_cast<QuadBatcher*>(context)->record(graph, target,
                                                                                      extent);
                                },
                            .context = ui.get()},
                    .scene = menu ? renderer::SceneMode::None : renderer::SceneMode::Render}),
               "renderFrame");
        ++frame;
        unwrap(f.device->present(swapchain), "present");
    }

    [[nodiscard]] Pair capture() {
        const std::uint64_t size = kBytesPerPixel * kExtent.width * kExtent.height;
        const auto host = [&](std::string_view name) {
            return hostBuffer(*f.device, size, rhi::MemoryLocation::Readback,
                              rhi::BufferUsage::TransferDst, name);
        };
        const rhi::BufferHandle generated = host("generated");
        const rhi::BufferHandle rendered = host("rendered");
        f.device->captureGeneration(swapchain, generated, rendered);
        present();
        unwrap(f.device->waitIdle(), "waitIdle");
        const rhi::Format format = f.device->swapchainInfo(swapchain).format;
        Pair pair{.generated = toRgba8(f.device->mappedBytes(generated), format),
                  .rendered = toRgba8(f.device->mappedBytes(rendered), format)};
        f.device->destroyBuffer(generated);
        f.device->destroyBuffer(rendered);
        return pair;
    }

    RendererFixture f;
    std::unique_ptr<platform::Window> window;
    std::unique_ptr<QuadBatcher> ui;
    rhi::SwapchainHandle swapchain;
    std::vector<renderer::InstanceDesc> instances;
    std::uint32_t frame = 0;
};

/// The largest difference of a channel.
[[nodiscard]] int worst(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    int out = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        out = std::max(out, std::abs(int{a[i]} - int{b[i]}));
    }
    return out;
}

} // namespace

TEST_CASE("a generated frame moves the scene halfway and keeps the UI") {
    if (environmentValue("KAGAMI_REQUIRE_FRAME_GENERATION") != "1") {
        MESSAGE("skipped: opens a window, set KAGAMI_REQUIRE_FRAME_GENERATION=1");
        return;
    }
    for (const auto encoding : {rhi::DisplayEncoding::Sdr, rhi::DisplayEncoding::Hdr10}) {
        CAPTURE(static_cast<int>(encoding));
        Stage stage(encoding);
        const rhi::SwapchainInfo info = stage.f.device->swapchainInfo(stage.swapchain);
        REQUIRE(info.frameGeneration);
        if (info.encoding != encoding) {
            MESSAGE("HDR10 skipped: the surface does not offer it");
            continue;
        }
        for (int i = 0; i < 12; ++i) {
            stage.present();
        }
        for (const bool interrupted : {false, true}) {
            CAPTURE(interrupted);
            if (interrupted) { // A menu has no generated frames, and the next needs a new start.
                stage.present(true);
                stage.present(true);
                stage.instances.front().current.position.x = -2.0;
                for (int i = 0; i < 10; ++i) {
                    stage.present();
                }
            }
            const Pair before = stage.capture();
            const Pair now = stage.capture();
            const double from = boxCenter(before.rendered);
            const double to = boxCenter(now.rendered);
            CHECK(to - from > 10.0);
            CHECK(boxCenter(now.generated) == doctest::Approx((from + to) / 2.0).epsilon(0.004));

            for (const Rect& panel : {kOpaque, kTranslucent}) {
                const auto generated = crop(now.generated, panel);
                const auto rendered = crop(now.rendered, panel);
                CHECK(worst(generated, rendered) <= (panel.y == kOpaque.y ? 0 : 3));
                CHECK(meanFlip(rendered, generated, panel.width, panel.height) < 0.005);
            }
            CHECK(meanFlip(now.rendered, now.generated, kExtent.width, kExtent.height) > 0.001);
        }
    }
}

} // namespace kagami::test

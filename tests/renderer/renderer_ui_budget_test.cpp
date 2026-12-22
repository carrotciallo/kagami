// SPDX-License-Identifier: Apache-2.0
// Gate G-budget (docs/ui.md §8): the GPU time of a dense UI, stages 7 and 8, over a lit 3D frame
// at 1440p, upscaled from 1080p like the other performance gates.

#include "text_fixture.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

constexpr platform::Extent kNative{.width = 2560, .height = 1440};
constexpr std::uint32_t kColumns = 100;
constexpr std::uint32_t kRows = 25;
constexpr std::size_t kQuads = std::size_t{kColumns} * kRows * 2;
constexpr std::size_t kGlyphs = 2000;

/// The time a measured GPU must keep; the gate only reports on the others.
struct Limit {
    std::uint32_t vendorId = 0;
    std::uint32_t deviceId = 0;
    double ms = 0.0;
};
constexpr std::array kLimits{Limit{.vendorId = 0x1002, .deviceId = 0x744C, .ms = 0.15}};

/// 2,500 rounded cells with a border each, which cover the frame once, below 2,000 glyphs.
void drawDenseUi(render_2d::QuadBatcher& batcher, const render_2d::TextLayout& text) {
    constexpr float kWidth = static_cast<float>(kNative.width) / kColumns;
    constexpr float kHeight = static_cast<float>(kNative.height) / kRows;
    batcher.clear();
    for (std::uint32_t i = 0; i < kColumns * kRows; ++i) {
        const std::uint32_t row = i / kColumns;
        const render_2d::UiRect cell{static_cast<float>(i % kColumns) * kWidth,
                                     static_cast<float>(row) * kHeight, kWidth, kHeight};
        batcher.rounded(cell, 6.0F, 0x182028C0U);
        batcher.rounded(cell, 6.0F, 0x80A0C0FFU, 1.5F);
    }
    batcher.text(text, 40.0F, 40.0F);
}

[[nodiscard]] double passMs(const renderer::GpuStats& stats, std::string_view name, double period) {
    const auto pass = std::ranges::find(stats.passes, name, &rg::PassTiming::name);
    return pass == stats.passes.end()
               ? 0.0
               : static_cast<double>(pass->end - pass->begin) * period * 1e-6;
}

[[nodiscard]] double median(std::vector<double> values) {
    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::ranges::nth_element(values, middle);
    return *middle;
}

} // namespace

TEST_CASE("G-budget: 5,000 quads and 2,000 glyphs at 1440p" * doctest::test_suite("gpu-perf")) {
    TextFixture t;
    std::string line;
    while (line.size() < kGlyphs) {
        line += "TheQuickBrownFoxJumpsOverTheLazyDog0123456789";
    }
    line.resize(kGlyphs);
    const render_2d::TextLayout text = t.layout(line, {.pixelSize = 24.0F}, 2400.0F);
    std::size_t glyphs = 0;
    for (const render_2d::TextLayoutLine& l : text.lines) {
        glyphs += l.glyphs.size();
    }
    REQUIRE(glyphs == kGlyphs);
    drawDenseUi(*t.batcher, text);
    t.atlas->waitForGlyphs();

    // The scene keeps the GPU busy, so it runs at its working clocks.
    const renderer::MeshId sphere = t.f.addMesh(makeSphere(32, 64));
    const std::array instances{renderer::InstanceDesc{.mesh = sphere,
                                                      .material = t.f.addMaterial({}),
                                                      .current = placeAt({0.0, 0.0, 0.0}),
                                                      .previous = placeAt({0.0, 0.0, 0.0})}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    const auto frame = [&](std::optional<renderer::OverlayRecorder> overlay, std::uint32_t index) {
        unwrap(t.f.device->beginFrame(), "beginFrame");
        unwrap(t.f.renderer->renderFrame({.camera = camera,
                                          .previousCamera = camera,
                                          .instances = instances,
                                          .resetHistory = index == 0,
                                          .frameIndex = index,
                                          .upscaling = renderer::Taau{.renderScale = 0.75F}},
                                         {.extent = kNative, .overlay = overlay}),
               "renderFrame");
        return t.f.renderer->stats();
    };
    const renderer::OverlayRecorder overlay{
        .record =
            [](void* context, rg::RenderGraph& graph, rg::TextureId target, platform::Extent size) {
                return static_cast<render_2d::QuadBatcher*>(context)->record(graph, target, size);
            },
        .context = t.batcher.get()};

    constexpr std::uint32_t kWarmup = 60;
    constexpr std::uint32_t kFrames = 360;
    const double period = t.f.device->timestampPeriod();
    std::vector<double> quads;
    std::vector<double> encode;
    for (std::uint32_t i = 0; i < kFrames; ++i) {
        drawDenseUi(*t.batcher, text);
        const renderer::GpuStats stats = frame(overlay, i);
        if (i >= kWarmup) {
            quads.push_back(passMs(stats, "ui_quads", period));
            encode.push_back(passMs(stats, "encode", period));
        }
    }
    std::vector<double> plain;
    for (std::uint32_t i = kFrames; i < kFrames + (2 * kWarmup); ++i) {
        const renderer::GpuStats stats = frame(std::nullopt, i);
        if (i >= kFrames + kWarmup) {
            plain.push_back(passMs(stats, "encode", period));
        }
    }

    const double total = median(quads) + median(encode);
    const rhi::AdapterInfo& adapter = t.f.device->adapter();
    MESSAGE(std::format("G-budget on {}: {} quads and {} glyphs, stage 7 {:.3f} ms, stage 8 {:.3f} "
                        "ms ({:.3f} ms without UI), together {:.3f} ms",
                        adapter.name, kQuads, glyphs, median(quads), median(encode), median(plain),
                        total));
    CHECK(median(quads) > 0.0);
    CHECK(median(encode) > 0.0);
    for (const Limit& limit : kLimits) {
        if (limit.vendorId == adapter.vendorId && limit.deviceId == adapter.deviceId) {
            CHECK(total <= limit.ms);
        }
    }
}

} // namespace kagami::test

// SPDX-License-Identifier: Apache-2.0
// Histogram auto-exposure on the GPU (docs/rendering.md §11): a uniform emitter fills the view,
// so the trimmed histogram mean is the bin center of its EV100. resetHistory snaps after the
// readback latency; brightening and darkening steps converge within 0.25 EV in 3 time
// constants.

#include "renderer_fixtures.hpp"

#include <kagami/shader_lib/passes.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace kagami::test {
namespace {

constexpr platform::Extent kExtent{.width = 64, .height = 64};
constexpr float kFrameSeconds = 1.0F / 60.0F;

/// Bin center of a uniform luminance, as shaders/exposure.slang bins it.
[[nodiscard]] double expectedEv(double luminance) {
    const double ev = std::log2(luminance * 100.0 / 12.5);
    const double t = (ev - gpu::kExposureMinEv) / (gpu::kExposureMaxEv - gpu::kExposureMinEv);
    const double binEv =
        (gpu::kExposureMaxEv - gpu::kExposureMinEv) / static_cast<double>(gpu::kExposureBins);
    return gpu::kExposureMinEv + ((std::floor(t * gpu::kExposureBins) + 0.5) * binEv);
}

/// A view-filling emitter whose luminance the caller picks by material.
struct ExposureScene {
    explicit ExposureScene(const RendererFixture& f)
        : fixture(&f), quad(f.addMesh(makeQuad())),
          bright(f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                                .emissive = {kBright, kBright, kBright},
                                .metallic = 0.0F})),
          dark(f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                              .emissive = {kDark, kDark, kDark},
                              .metallic = 0.0F})) {}

    /// Renders `frames` frames of the emitter, resetting history on the first if `reset`;
    /// returns the EV100 of the last.
    [[nodiscard]] float render(renderer::MaterialId material, int frames, bool reset) const {
        const renderer::Placement place = placeAt({}, {20.0F, 20.0F, 1.0F});
        const std::array instances{renderer::InstanceDesc{
            .mesh = quad, .material = material, .current = place, .previous = place}};
        renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
        camera.exposure = renderer::ExposureMode::Auto;
        for (int i = 0; i < frames; ++i) {
            unwrap(fixture->device->beginFrame(), "beginFrame");
            unwrap(fixture->renderer->renderFrame({.camera = camera,
                                                   .previousCamera = camera,
                                                   .instances = instances,
                                                   .directLighting = false,
                                                   .indirectLighting = false,
                                                   .resetHistory = reset && i == 0,
                                                   .deltaSeconds = kFrameSeconds},
                                                  {.extent = kExtent}),
                   "renderFrame");
        }
        return fixture->renderer->stats().ev100;
    }

    static constexpr float kBright = 1.0F;
    static constexpr float kDark = 0.07F;
    const RendererFixture* fixture;
    renderer::MeshId quad;
    renderer::MaterialId bright;
    renderer::MaterialId dark;
};

/// Mean radiance (absolute, before the DRT) of a sunlit white floor after `steps` runs of
/// (EV100, frames) in Temporal accumulation, resetting history only on the first frame.
[[nodiscard]] double litMeanRadiance(const RendererFixture& f,
                                     std::initializer_list<std::pair<float, int>> steps) {
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId white = f.addMaterial({.metallic = 0.0F, .specular = 0.0F});
    const renderer::Placement place = placeAt({}, {10.0F, 10.0F, 1.0F});
    const std::array instances{renderer::InstanceDesc{
        .mesh = quad, .material = white, .current = place, .previous = place}};
    const std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional, .intensity = 2.0F}};
    renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    bool first = true;
    int remaining = 0;
    for (const auto& [ev100, frames] : steps) {
        remaining += frames;
    }
    for (const auto& [ev100, frames] : steps) {
        camera.ev100 = ev100;
        for (int i = 0; i < frames; ++i) {
            --remaining;
            unwrap(f.device->beginFrame(), "beginFrame");
            unwrap(
                f.renderer->renderFrame({.camera = camera,
                                         .previousCamera = camera,
                                         .instances = instances,
                                         .lights = lights,
                                         .accumulation = renderer::Accumulation::Temporal,
                                         .resetHistory = std::exchange(first, false)},
                                        {.extent = kExtent,
                                         .readbacks = remaining == 0 ? renderer::Readback::Radiance
                                                                     : renderer::Readback::None}),
                "renderFrame");
        }
    }
    const renderer::FrameReadback r = value(f.renderer->readback(), "readback");
    double sum = 0.0;
    for (std::size_t i = 0; i < r.radiance.size(); i += 4) {
        sum += r.radiance[i + 1];
    }
    return 4.0 * sum / static_cast<double>(r.radiance.size());
}

} // namespace

TEST_CASE("Exposure: pre-exposed histories follow an EV100 step without a brightness lag") {
    // The denoiser, translucent and fog histories store radiance times the frame's exposure; a
    // 2 EV step multiplies their stored values by 4 relative to the new exposure unless rescaled.
    double stepped = 0.0;
    double steady = 0.0;
    {
        const RendererFixture f;
        stepped = litMeanRadiance(f, {{0.0F, 24}, {2.0F, 1}});
    }
    {
        const RendererFixture f;
        steady = litMeanRadiance(f, {{2.0F, 25}});
    }
    CAPTURE(stepped);
    CAPTURE(steady);
    REQUIRE(steady > 0.0);
    CHECK(std::abs((stepped / steady) - 1.0) <= 0.02);
}

TEST_CASE("Auto-exposure: resetHistory snaps to the histogram target after the readback "
          "latency" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const ExposureScene scene(f);
    // The reset frame and the next hold the camera's EV100 (0) until the histogram arrives.
    CHECK(scene.render(scene.bright, 2, true) == 0.0F);
    CHECK(scene.render(scene.bright, 1, false) ==
          doctest::Approx(expectedEv(ExposureScene::kBright)).epsilon(1e-5));
    // A cut to the darker emitter snaps again, discarding the bright frames still in flight.
    CHECK(scene.render(scene.dark, 2, true) ==
          doctest::Approx(expectedEv(ExposureScene::kBright)).epsilon(1e-5));
    CHECK(scene.render(scene.dark, 1, false) ==
          doctest::Approx(expectedEv(ExposureScene::kDark)).epsilon(1e-5));
}

TEST_CASE("Auto-exposure: brightening and darkening steps converge within 0.25 EV in 3 time "
          "constants" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const ExposureScene scene(f);
    const double bright = expectedEv(ExposureScene::kBright);
    const double dark = expectedEv(ExposureScene::kDark);
    CHECK(scene.render(scene.bright, 3, true) == doctest::Approx(bright).epsilon(1e-5));
    // The scene darkens without a reset: the image brightens with the 0.3 s constant, plus
    // kFramesInFlight frames of latency.
    const auto frames = [](double tau) {
        return static_cast<int>(std::ceil(3.0 * tau / kFrameSeconds)) + 2;
    };
    const double brightened = scene.render(scene.dark, frames(0.3), false);
    CAPTURE(brightened);
    CHECK(std::abs(brightened - dark) <= 0.25);
    // Half the brightening time is not enough: the step is still more than 0.25 EV away.
    const double halfway = scene.render(scene.bright, frames(1.0) / 2, false);
    CAPTURE(halfway);
    CHECK(std::abs(halfway - bright) > 0.25);
    const double darkened = scene.render(scene.bright, frames(1.0) - (frames(1.0) / 2), false);
    CAPTURE(darkened);
    CHECK(std::abs(darkened - bright) <= 0.25);
}

TEST_CASE("Auto-exposure: weighted histogram matches pixel counts at partial tiles" *
          doctest::test_suite("gpu-smoke")) {
    auto device = createDevice();
    std::ifstream file(std::string(KAGAMI_SHADER_DIR) + "/exposure.spv", std::ios::binary);
    REQUIRE(file.good());
    const std::vector<char> bytes((std::istreambuf_iterator<char>(file)),
                                  std::istreambuf_iterator<char>());
    REQUIRE(bytes.size() % sizeof(std::uint32_t) == 0);
    std::vector<std::uint32_t> spirv(bytes.size() / sizeof(std::uint32_t));
    std::memcpy(spirv.data(), bytes.data(), bytes.size());
    const auto pipeline =
        value(device->createComputePipeline({.compute = {spirv, "histogramMain"}}),
              "create histogram pipeline");
    for (const platform::Extent extent : {platform::Extent{1, 1}, {17, 19}, {65, 63}, {32, 16}}) {
        CAPTURE(extent.width);
        CAPTURE(extent.height);
        for (const std::uint32_t pattern : {0U, 1U, 2U}) {
            CAPTURE(pattern);
            std::array<std::uint32_t, gpu::kExposureBins> expected{};
            std::vector<std::array<float, 4>> pixels;
            for (std::uint32_t y = 0; y < extent.height; ++y) {
                for (std::uint32_t x = 0; x < extent.width; ++x) {
                    const std::array bins{64U, 32U + (((x + y) % 2) * 64U),
                                          (x + (y * extent.width)) % gpu::kExposureBins};
                    const std::uint32_t bin = bins.at(pattern);
                    const float ev =
                        gpu::kExposureMinEv + (((static_cast<float>(bin) + 0.5F) *
                                                (gpu::kExposureMaxEv - gpu::kExposureMinEv)) /
                                               static_cast<float>(gpu::kExposureBins));
                    const float luminance = std::exp2(ev) * 0.125F;
                    pixels.push_back({luminance, luminance, luminance, 1.0F});
                    const float nx =
                        (((static_cast<float>(x) + 0.5F) / static_cast<float>(extent.width)) *
                         2.0F) -
                        1.0F;
                    const float ny =
                        (((static_cast<float>(y) + 0.5F) / static_cast<float>(extent.height)) *
                         2.0F) -
                        1.0F;
                    const float weight = 1.0F - (0.375F * ((nx * nx) + (ny * ny)));
                    expected.at(bin) += static_cast<std::uint32_t>(std::lround(weight * 16.0F));
                }
            }
            const auto texture =
                value(device->createTexture(
                          {.width = extent.width,
                           .height = extent.height,
                           .format = rhi::Format::Rgba32Float,
                           .usage = rhi::TextureUsage::Storage | rhi::TextureUsage::TransferDst}),
                      "create histogram input");
            const auto staging =
                hostBuffer(*device, pixels.size() * sizeof(pixels[0]), rhi::MemoryLocation::Upload,
                           rhi::BufferUsage::TransferSrc);
            upload(*device, staging, std::span<const std::array<float, 4>>(pixels));
            gpu::FrameConstants constants{};
            constants.nativeExtent = {extent.width, extent.height};
            const auto frame = hostBuffer(*device, sizeof(constants), rhi::MemoryLocation::Upload,
                                          rhi::BufferUsage::Storage);
            upload(*device, frame, std::span<const gpu::FrameConstants>(&constants, 1));
            const auto output =
                hostBuffer(*device, sizeof(expected), rhi::MemoryLocation::Readback,
                           rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst);
            const gpu::ExposureParams params{.frame = device->bufferAddress(frame),
                                             .histogram = device->bufferAddress(output),
                                             .radiance = device->storageIndex(texture)};
            rg::RenderGraph graph(device.get());
            runFrame(*device, graph, [&](rg::RenderGraph& g) {
                auto input = g.importTexture(texture, {.name = "histogram input"});
                const auto src = importBuffer(g, staging, "pixels");
                const auto scene = importBuffer(g, frame, "constants");
                auto out = importBuffer(g, output, "bins");
                {
                    auto pass = g.addPass(
                        "upload", rhi::QueueType::Graphics, [src, input](rg::PassContext& c) {
                            c.commands().copyBufferToTexture(c.buffer(src), 0, c.texture(input));
                        });
                    pass.read(src, rg::Access::TransferSrc);
                    input = pass.write(input, rg::Access::TransferDst);
                }
                {
                    auto pass =
                        g.addPass("clear", rhi::QueueType::Graphics, [out](rg::PassContext& c) {
                            c.commands().fillBuffer(c.buffer(out), 0,
                                                    gpu::kExposureBins * sizeof(std::uint32_t), 0);
                        });
                    out = pass.write(out, rg::Access::TransferDst);
                }
                {
                    auto pass = g.addPass("histogram", rhi::QueueType::Graphics,
                                          [params, pipeline, extent](rg::PassContext& c) {
                                              c.commands().bindPipeline(pipeline);
                                              c.commands().pushConstants(params);
                                              c.commands().dispatch((extent.width + 15) / 16,
                                                                    (extent.height + 15) / 16, 1);
                                          });
                    pass.read(scene, rg::Access::StorageRead, rg::ShaderStages::Compute);
                    pass.read(input, rg::Access::StorageRead, rg::ShaderStages::Compute);
                    out = pass.write(out, rg::Access::StorageWrite, rg::ShaderStages::Compute);
                }
                exportToHost(g, out);
                return out;
            });
            const auto actual = readback<std::uint32_t>(*device, output);
            REQUIRE(actual.size() == expected.size());
            for (std::size_t bin = 0; bin < expected.size(); ++bin) {
                CAPTURE(bin);
                CHECK(actual.at(bin) == expected.at(bin));
            }
            device->destroyBuffer(output);
            device->destroyBuffer(frame);
            device->destroyBuffer(staging);
            device->destroyTexture(texture);
        }
    }
    device->destroyPipeline(pipeline);
    unwrap(device->waitIdle(), "retire histogram resources");
    requireCleanValidation(*device);
}

} // namespace kagami::test

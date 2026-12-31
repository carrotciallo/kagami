// SPDX-License-Identifier: Apache-2.0
// End-to-end renderer GPU tests for runtime TSNC neural texture set decoding and mip generation.

#include "cooker.hpp"
#include "renderer_fixtures.hpp"
#include "scratch_dir.hpp"
#include "tsnc_codec.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/tsnc.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <span>
#include <vector>

namespace kagami::test {
namespace {

constexpr platform::Extent kExtent{.width = 64, .height = 64};

[[nodiscard]] std::vector<float> makeSyntheticPbr(std::uint32_t width, std::uint32_t height,
                                                  std::uint32_t channels) {
    std::vector<float> pixels(std::size_t{width} * height * channels, 0.0F);
    for (std::uint32_t y = 0; y < height; ++y) {
        const float v = (static_cast<float>(y) + 0.5F) / static_cast<float>(height);
        for (std::uint32_t x = 0; x < width; ++x) {
            const float u = (static_cast<float>(x) + 0.5F) / static_cast<float>(width);
            const float brickX = std::sin(u * 4.0F * kPi);
            const float brickY = std::sin(v * 4.0F * kPi);
            const float pattern = 0.5F + (0.5F * brickX * brickY);
            const std::size_t base = ((std::size_t{y} * width) + x) * channels;
            // BaseColor (sRGB [0, 1])
            pixels[base + 0] = std::clamp(0.25F + (0.55F * pattern), 0.0F, 1.0F);
            pixels[base + 1] = std::clamp(0.20F + (0.45F * (1.0F - pattern)), 0.0F, 1.0F);
            pixels[base + 2] = std::clamp(0.18F + (0.30F * u), 0.0F, 1.0F);
            // Tangent-space normal (RGB packed [0, 1])
            const float nx = 0.25F * std::cos(u * 4.0F * kPi);
            const float ny = 0.25F * std::cos(v * 4.0F * kPi);
            const float nz = std::sqrt(std::max(1.0F - (nx * nx) - (ny * ny), 0.0F));
            pixels[base + 3] = (nx * 0.5F) + 0.5F;
            pixels[base + 4] = (ny * 0.5F) + 0.5F;
            pixels[base + 5] = (nz * 0.5F) + 0.5F;
            // MetalRough (R unused/AO, G roughness, B metallic)
            pixels[base + 6] = 1.0F;
            pixels[base + 7] = std::clamp(0.25F + (0.5F * pattern), 0.0F, 1.0F);
            pixels[base + 8] = (u > 0.5F) ? 0.85F : 0.05F;
        }
    }
    return pixels;
}

[[nodiscard]] std::uint8_t floatToUnorm8(float v) noexcept {
    return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0F, 1.0F) * 255.0F));
}

[[nodiscard]] double srgbToLinear(double c) noexcept {
    return c <= 0.04045 ? (c / 12.92) : std::pow((c + 0.055) / 1.055, 2.4);
}

[[nodiscard]] double linearToSrgb(double c) noexcept {
    const double v = std::clamp(c, 0.0, 1.0);
    return v <= 0.0031308 ? (12.92 * v) : ((1.055 * std::pow(v, 1.0 / 2.4)) - 0.055);
}

[[nodiscard]] std::array<double, 4> downsampleTexel(const std::vector<std::byte>& prev,
                                                    std::uint32_t sw, std::uint32_t sh,
                                                    std::uint32_t x, std::uint32_t y, bool srgb,
                                                    bool normal) {
    const std::uint32_t x0 = x * 2U;
    const std::uint32_t y0 = y * 2U;
    const std::uint32_t x1 = std::min(x0 + 1U, sw - 1U);
    const std::uint32_t y1 = std::min(y0 + 1U, sh - 1U);
    const std::array<std::size_t, 4> idx{
        ((std::size_t{y0} * sw) + x0) * 4U, ((std::size_t{y0} * sw) + x1) * 4U,
        ((std::size_t{y1} * sw) + x0) * 4U, ((std::size_t{y1} * sw) + x1) * 4U};
    std::array<double, 4> acc{};
    for (const std::size_t p : idx) {
        for (std::size_t c = 0; c < 4U; ++c) {
            const double v =
                static_cast<double>(std::to_integer<std::uint8_t>(prev[p + c])) / 255.0;
            if (srgb && c < 3U) {
                acc[c] += srgbToLinear(v);
            } else if (normal && c < 3U) {
                acc[c] += (v * 2.0) - 1.0;
            } else {
                acc[c] += v;
            }
        }
    }
    std::array<double, 4> out{acc[0] * 0.25, acc[1] * 0.25, acc[2] * 0.25, acc[3] * 0.25};
    if (srgb) {
        out[0] = linearToSrgb(out[0]);
        out[1] = linearToSrgb(out[1]);
        out[2] = linearToSrgb(out[2]);
    } else if (normal) {
        const double len = std::sqrt((acc[0] * acc[0]) + (acc[1] * acc[1]) + (acc[2] * acc[2]));
        const double inv = len > 1e-4 ? (1.0 / len) : 0.0;
        out[0] = len > 1e-4 ? ((acc[0] * inv * 0.5) + 0.5) : 0.5;
        out[1] = len > 1e-4 ? ((acc[1] * inv * 0.5) + 0.5) : 0.5;
        out[2] = len > 1e-4 ? ((acc[2] * inv * 0.5) + 0.5) : 1.0;
    }
    return out;
}

[[nodiscard]] std::vector<std::vector<std::byte>>
packReferenceMipChain(std::span<const float> pixels, std::uint32_t width, std::uint32_t height,
                      std::uint32_t channelCount, std::uint32_t chOffset, bool srgb, bool normal) {
    std::vector<std::vector<std::byte>> chain;
    std::vector<std::byte> mip0(std::size_t{width} * height * 4U);
    for (std::uint32_t i = 0; i < width * height; ++i) {
        const std::size_t src = std::size_t{i} * channelCount;
        const std::size_t dst = std::size_t{i} * 4U;
        mip0[dst + 0] = std::byte{floatToUnorm8(pixels[src + chOffset + 0])};
        mip0[dst + 1] = std::byte{floatToUnorm8(pixels[src + chOffset + 1])};
        mip0[dst + 2] = std::byte{floatToUnorm8(pixels[src + chOffset + 2])};
        mip0[dst + 3] = std::byte{255U};
    }
    chain.push_back(std::move(mip0));
    std::uint32_t sw = width;
    std::uint32_t sh = height;
    while (sw > 1U || sh > 1U) {
        const std::uint32_t dw = std::max(sw >> 1U, 1U);
        const std::uint32_t dh = std::max(sh >> 1U, 1U);
        std::vector<std::byte> next(std::size_t{dw} * dh * 4U);
        for (std::uint32_t y = 0; y < dh; ++y) {
            for (std::uint32_t x = 0; x < dw; ++x) {
                const auto out = downsampleTexel(chain.back(), sw, sh, x, y, srgb, normal);
                const std::size_t dst = ((std::size_t{y} * dw) + x) * 4U;
                for (std::size_t c = 0; c < 4U; ++c) {
                    next[dst + c] = std::byte{floatToUnorm8(static_cast<float>(out[c]))};
                }
            }
        }
        chain.push_back(std::move(next));
        sw = dw;
        sh = dh;
    }
    return chain;
}

[[nodiscard]] runtime::TsncTextureSet toRuntimeSet(const tsnc::TsncAsset& asset,
                                                   std::vector<runtime::TsncMapDesc> maps) {
    runtime::TsncTextureSet set{.width = asset.width,
                                .height = asset.height,
                                .channelCount = asset.channelCount,
                                .weightsFp16 = asset.weightsFp16,
                                .maps = std::move(maps)};
    set.latents.reserve(asset.latents.size());
    for (const tsnc::LatentPlane& p : asset.latents) {
        runtime::TsncLatentPlane out{.width = p.width, .height = p.height};
        out.bc1Bytes.resize(p.bc1Bytes.size());
        std::memcpy(out.bc1Bytes.data(), p.bc1Bytes.data(), p.bc1Bytes.size());
        set.latents.push_back(std::move(out));
    }
    return set;
}

[[nodiscard]] renderer::FrameReadback renderLitQuad(const RendererFixture& f, renderer::MeshId quad,
                                                    renderer::MaterialId material) {
    const renderer::Placement placement = placeAt({0.0, 0.0, 0.0}, {1.6F, 1.6F, 1.0F});
    const std::array<renderer::InstanceDesc, 1> instances{
        renderer::InstanceDesc{.mesh = quad,
                               .material = material,
                               .entity = 42,
                               .current = placement,
                               .previous = placement}};
    const std::array<renderer::LightDesc, 1> lights{renderer::LightDesc{
        .type = renderer::LightType::Directional,
        .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.25F)),
        .intensity = 4.0F,
        .color = {1.0F, 1.0F, 1.0F}}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 1.8});
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .lights = lights,
                                    .directLighting = true,
                                    .indirectLighting = false};
    const renderer::FrameTarget target{.extent = kExtent,
                                       .readbacks = renderer::Readback::Radiance};
    return f.render(frame, target, 1);
}

} // namespace

TEST_CASE("renderer tsnc: GPU-decoded neural texture set matches reference lit shading" *
          doctest::test_suite("gpu-smoke")) {
    RendererFixture f;
    constexpr std::uint32_t kSize = 128;
    constexpr std::uint32_t kChannels = 9;

    const std::vector<float> pbr = makeSyntheticPbr(kSize, kSize, kChannels);
    auto codec = value(tsnc::TsncCodec::create(*f.device, KAGAMI_TSNC_SHADER_DIR), "TsncCodec");
    const tsnc::EncodeResult encoded = value(
        codec->encode(
            tsnc::TextureSetInput{
                .width = kSize, .height = kSize, .channelCount = kChannels, .pixels = pbr},
            tsnc::EncodeOptions{.quality = tsnc::QualityPreset::Medium, .steps = 300, .seed = 7}),
        "TsncCodec::encode");
    REQUIRE(encoded.asset.latents.size() == gpu::kTsncMaxLatents);

    const tsnc::DecodeResult decodedCheck =
        value(codec->decode(encoded.asset, tsnc::DecodeBackend::Fma), "TsncCodec::decode");
    const tsnc::QualityMetrics metrics = tsnc::computeMetrics(pbr, decodedCheck.pixels, kChannels);
    MESSAGE("TSNC 128x128 encode PSNR=", metrics.overallPsnrDb, " dB, RMSE=", metrics.overallRmse);

    const std::vector<runtime::TsncMapDesc> maps{
        {.channelOffset = 0, .channelCount = 3, .srgb = true},
        {.channelOffset = 3, .channelCount = 3, .srgb = false, .reconstructNormalZ = true},
        {.channelOffset = 6, .channelCount = 3, .srgb = false},
    };
    const runtime::TsncTextureSet runtimeSet = toRuntimeSet(encoded.asset, maps);
    const std::vector<std::byte> blob = value(runtime::writeTsnc(runtimeSet), "writeTsnc");
    const runtime::TsncTextureSet restored = value(runtime::readTsnc(blob), "readTsnc");
    REQUIRE(restored.maps.size() == 3);

    const std::vector<renderer::ImageId> neuralIds =
        value(runtime::uploadTsncTextureSet(*f.renderer, restored, {}, "tsnc_pbr"),
              "uploadTsncTextureSet");
    REQUIRE(neuralIds.size() == 3);

    const auto addRefImage = [&](std::span<const float> src, std::uint32_t chOffset,
                                 rhi::Format fmt, bool srgb, bool normal, std::string_view name) {
        const std::vector<std::vector<std::byte>> mips =
            packReferenceMipChain(src, kSize, kSize, kChannels, chOffset, srgb, normal);
        return value(
            f.renderer->addImage(
                {.width = kSize, .height = kSize, .format = fmt, .mips = mips, .name = name}),
            "addImage ref");
    };
    const renderer::ImageId decBase =
        addRefImage(decodedCheck.pixels, 0, rhi::Format::Rgba8Srgb, true, false, "dec_base");
    const renderer::ImageId decNormal =
        addRefImage(decodedCheck.pixels, 3, rhi::Format::Rgba8Unorm, false, true, "dec_normal");
    const renderer::ImageId decMr =
        addRefImage(decodedCheck.pixels, 6, rhi::Format::Rgba8Unorm, false, false, "dec_mr");

    const renderer::ImageId refBase =
        addRefImage(pbr, 0, rhi::Format::Rgba8Srgb, true, false, "ref_base");
    const renderer::ImageId refNormal =
        addRefImage(pbr, 3, rhi::Format::Rgba8Unorm, false, true, "ref_normal");
    const renderer::ImageId refMr =
        addRefImage(pbr, 6, rhi::Format::Rgba8Unorm, false, false, "ref_mr");

    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId neuralMat = f.addMaterial(
        {.baseColor = neuralIds[0], .normal = neuralIds[1], .metalRough = neuralIds[2]});
    const renderer::MaterialId decMat =
        f.addMaterial({.baseColor = decBase, .normal = decNormal, .metalRough = decMr});
    const renderer::MaterialId refMat =
        f.addMaterial({.baseColor = refBase, .normal = refNormal, .metalRough = refMr});

    const renderer::FrameReadback neuralFrame = renderLitQuad(f, quad, neuralMat);
    const renderer::FrameReadback decFrame = renderLitQuad(f, quad, decMat);
    const renderer::FrameReadback refFrame = renderLitQuad(f, quad, refMat);

    const auto meanAbsDiff = [](const renderer::FrameReadback& a,
                                const renderer::FrameReadback& b) {
        double sumDiff = 0.0;
        double sumB = 0.0;
        std::size_t count = 0;
        for (std::uint32_t y = 16; y < 48; ++y) {
            for (std::uint32_t x = 16; x < 48; ++x) {
                const std::size_t idx = ((std::size_t{y} * kExtent.width) + x) * 4U;
                for (std::size_t c = 0; c < 3; ++c) {
                    sumDiff += std::abs(static_cast<double>(a.radiance[idx + c]) -
                                        static_cast<double>(b.radiance[idx + c]));
                    sumB += std::abs(static_cast<double>(b.radiance[idx + c]));
                    ++count;
                }
            }
        }
        return std::pair{sumDiff / static_cast<double>(count), sumB / static_cast<double>(count)};
    };

    const auto [parityDiff, meanDec] = meanAbsDiff(neuralFrame, decFrame);
    const auto [gtDiff, meanRef] = meanAbsDiff(neuralFrame, refFrame);
    MESSAGE("TSNC runtime vs standalone-CPU-mip parityDiff=", parityDiff,
            ", vs groundTruth gtDiff=", gtDiff, ", meanRef=", meanRef);
    CHECK(meanRef > 0.1);
    CHECK(parityDiff < 0.01 * meanDec);
    CHECK(gtDiff < 0.15 * meanRef);
}

TEST_CASE("renderer tsnc: validation errors and pending removal safety" *
          doctest::test_suite("gpu-smoke")) {
    RendererFixture f;

    // Invalid empty descriptor must fail cleanly.
    CHECK_FALSE(f.renderer->addNeuralTextureSet({}).has_value());

    std::vector<std::byte> bc1(runtime::tsncPlaneBytes(16, 16), std::byte{0});
    std::array<std::uint16_t, gpu::kTsncWeightCount> weights{};
    const std::array<renderer::NeuralLatentPlane, 1> latents{
        renderer::NeuralLatentPlane{.width = 16, .height = 16, .bc1Bytes = bc1}};
    const std::array<renderer::NeuralTextureMapDesc, 2> maps{
        renderer::NeuralTextureMapDesc{
            .channelOffset = 0, .channelCount = 3, .format = rhi::Format::Rgba8Srgb, .name = "a"},
        renderer::NeuralTextureMapDesc{
            .channelOffset = 3, .channelCount = 3, .format = rhi::Format::Rgba8Unorm, .name = "b"}};

    // Out-of-range channel slice must be rejected.
    CHECK_FALSE(f.renderer
                    ->addNeuralTextureSet({.width = 16,
                                           .height = 16,
                                           .channelCount = 4,
                                           .latents = latents,
                                           .weightsFp16 = weights,
                                           .maps = maps})
                    .has_value());

    // Valid set: cancel map 0 before the first frame, render using map 1, then remove map 1.
    const std::vector<renderer::ImageId> ids =
        value(f.renderer->addNeuralTextureSet({.width = 16,
                                               .height = 16,
                                               .channelCount = 6,
                                               .latents = latents,
                                               .weightsFp16 = weights,
                                               .maps = maps,
                                               .name = "partial"}),
              "addNeuralTextureSet");
    REQUIRE(ids.size() == 2);
    unwrap(f.renderer->removeImage(ids[0]), "remove pending neural image");

    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId mat = f.addMaterial({.metalRough = ids[1]});
    (void)renderLitQuad(f, quad, mat);

    unwrap(f.renderer->removeMaterial(mat), "removeMaterial");
    unwrap(f.renderer->removeImage(ids[1]), "remove remaining neural image");
}

TEST_CASE("renderer tsnc: cooked .kmat referencing .ktsnc loads, renders, and unloads cleanly" *
          doctest::test_suite("gpu-smoke")) {
    RendererFixture f;
    constexpr std::uint32_t kSize = 64;
    constexpr std::uint32_t kChannels = 9;

    const std::vector<float> pbr = makeSyntheticPbr(kSize, kSize, kChannels);
    auto codec = value(tsnc::TsncCodec::create(*f.device, KAGAMI_TSNC_SHADER_DIR), "TsncCodec");
    const tsnc::EncodeResult encoded = value(
        codec->encode(
            tsnc::TextureSetInput{
                .width = kSize, .height = kSize, .channelCount = kChannels, .pixels = pbr},
            tsnc::EncodeOptions{.quality = tsnc::QualityPreset::Low, .steps = 150, .seed = 11}),
        "TsncCodec::encode");

    const std::vector<runtime::TsncMapDesc> maps{
        {.channelOffset = 0, .channelCount = 3, .srgb = true},
        {.channelOffset = 3, .channelCount = 3, .srgb = false, .reconstructNormalZ = true},
        {.channelOffset = 6, .channelCount = 3, .srgb = false},
    };
    const std::vector<std::byte> tsncBlob =
        value(runtime::writeTsnc(toRuntimeSet(encoded.asset, maps)), "writeTsnc");

    const ScratchDir root("renderer-tsnc-kmat");
    const std::filesystem::path src = root.path() / "src";
    const std::filesystem::path out = root.path() / "out";
    std::filesystem::create_directories(src);

    const Guid tsncGuid = deriveGuid(Guid{}, "gpu-tsnc-bundle");
    const Guid matGuid = deriveGuid(Guid{}, "gpu-tsnc-kmat");
    unwrap(platform::writeFileAtomic(src / "pbr.ktsnc", tsncBlob), "write ktsnc");
    const auto writeStr = [](const std::filesystem::path& p, std::string_view s) {
        unwrap(platform::writeFileAtomic(p, std::as_bytes(std::span(s.data(), s.size()))),
               "write text");
    };
    writeStr(src / "pbr.ktsnc.meta.json", std::format(R"({{"guid": "{}"}})", toString(tsncGuid)));
    writeStr(src / "pbr.material.json", std::format(R"({{
                 "baseColor": [1.0, 1.0, 1.0, 1.0],
                 "metallic": 1.0,
                 "roughness": 1.0,
                 "neuralTextureSet": "{}",
                 "neuralMaps": ["baseColor", "normal", "metalRough"]
             }})",
                                                    toString(tsncGuid)));
    writeStr(src / "pbr.material.json.meta.json",
             std::format(R"({{"guid": "{}"}})", toString(matGuid)));

    cooker::Cooker cooker =
        value(cooker::Cooker::open({.sourceRoot = src, .outDir = out}), "Cooker::open");
    const cooker::CookStats stats = value(cooker.cookAll(), "cookAll");
    REQUIRE(stats.failed == 0);

    runtime::AssetLibrary library = value(runtime::AssetLibrary::open(out), "AssetLibrary::open");
    const renderer::MaterialId mat =
        value(library.loadMaterial(*f.renderer, matGuid), "loadMaterial");
    // Second load hits the cache without re-decoding.
    CHECK(value(library.loadMaterial(*f.renderer, matGuid), "loadMaterial cached") == mat);

    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::FrameReadback frame = renderLitQuad(f, quad, mat);
    double sum = 0.0;
    for (std::uint32_t y = 24; y < 40; ++y) {
        for (std::uint32_t x = 24; x < 40; ++x) {
            const std::size_t idx = ((std::size_t{y} * kExtent.width) + x) * 4U;
            sum += frame.radiance[idx] + frame.radiance[idx + 1] + frame.radiance[idx + 2];
        }
    }
    CHECK(sum > 50.0);

    library.unload(*f.renderer, {});
    CHECK_FALSE(library.findMaterial(matGuid).has_value());
}

} // namespace kagami::test

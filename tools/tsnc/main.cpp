// SPDX-License-Identifier: Apache-2.0
// Standalone CLI tool for Kagami TSNC (Vulkan 1.4 + Slang Auto-Diff neural texture compression).

#include "tsnc_codec.hpp"

#include <kagami/rhi/device.hpp>

#include <stb_image.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace tsnc = kagami::tsnc;
namespace rhi = kagami::rhi;

struct CliArgs {
    bool bench = false;
    bool validation = false;
    std::string encodeOut;
    std::vector<std::string> inputs;
    std::uint32_t size = 512;
    std::uint32_t steps = 800;
    tsnc::QualityPreset quality = tsnc::QualityPreset::Medium;
    std::string shaderDir = KAGAMI_TSNC_SHADER_DIR;
};

struct LoadedTextureSet {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t channels = 0;
    std::vector<float> pixels;
};

std::array<float, 9> syntheticPbrPixel(float u, float v) {
    const float row = std::floor(v * 8.0F);
    const float fu = std::fmod((u * 4.0F) + (std::fmod(row, 2.0F) * 0.5F), 1.0F);
    const float fv = std::fmod(v * 8.0F, 1.0F);
    const bool mortar = fu < 0.06F || fv < 0.08F;

    const float grain = 0.5F + (0.25F * std::sin((u * 48.0F) + (0.8F * std::sin(v * 18.0F)))) +
                        (0.25F * std::cos((v * 64.0F) - (u * 24.0F)));
    const float rx = (fu - 0.5F) * 2.0F;
    const float ry = (fv - 0.5F) * 2.0F;
    const bool rivet = !mortar && ((rx * rx) + (ry * ry)) < 0.045F;

    float r = 0.45F + (0.32F * grain);
    float g = 0.22F + (0.16F * grain);
    float b = 0.15F + (0.09F * grain);
    float nx = 0.25F * std::cos(u * 48.0F);
    float ny = 0.25F * std::sin(v * 64.0F);
    float roughness = 0.55F + (0.25F * grain);
    float metallic = 0.02F;
    float ao = 0.78F + (0.2F * fv);

    if (mortar) {
        r = 0.24F;
        g = 0.23F;
        b = 0.21F;
        nx = 0.0F;
        ny = 0.0F;
        roughness = 0.92F;
        ao = 0.45F;
    } else if (rivet) {
        r = 0.78F;
        g = 0.64F;
        b = 0.32F;
        nx = rx * 1.8F;
        ny = ry * 1.8F;
        roughness = 0.18F;
        metallic = 0.96F;
        ao = 0.85F;
    }
    const float nz = std::sqrt(std::max(1.0F - (nx * nx) - (ny * ny), 0.04F));
    return {std::clamp(r, 0.0F, 1.0F),
            std::clamp(g, 0.0F, 1.0F),
            std::clamp(b, 0.0F, 1.0F),
            std::clamp((nx * 0.5F) + 0.5F, 0.0F, 1.0F),
            std::clamp((ny * 0.5F) + 0.5F, 0.0F, 1.0F),
            std::clamp((nz * 0.5F) + 0.5F, 0.0F, 1.0F),
            roughness,
            metallic,
            ao};
}

std::vector<float> makeSyntheticPbr(std::uint32_t width, std::uint32_t height) {
    constexpr std::uint32_t kChannels = 9U;
    std::vector<float> out(std::size_t{width} * height * kChannels);
    for (std::uint32_t y = 0; y < height; ++y) {
        const float v = (static_cast<float>(y) + 0.5F) / static_cast<float>(height);
        for (std::uint32_t x = 0; x < width; ++x) {
            const float u = (static_cast<float>(x) + 0.5F) / static_cast<float>(width);
            const auto pix = syntheticPbrPixel(u, v);
            const std::size_t base = ((std::size_t{y} * width) + x) * kChannels;
            std::ranges::copy(pix, out.begin() + static_cast<std::ptrdiff_t>(base));
        }
    }
    return out;
}

tsnc::QualityPreset parseQuality(std::string_view name) {
    if (name == "low") {
        return tsnc::QualityPreset::Low;
    }
    if (name == "high") {
        return tsnc::QualityPreset::High;
    }
    return tsnc::QualityPreset::Medium;
}

void printUsage() {
    std::cout << "Usage:\n"
                 "  kagami_tsnc --bench [--size N] [--steps S] [--quality low|medium|high]\n"
                 "                      [--validation]\n"
                 "  kagami_tsnc --encode <out.ktsnc> --in <img1.png> [--in <img2.png> ...]\n"
                 "                      [--steps S] [--quality low|medium|high]\n";
}

std::optional<CliArgs> parseArgs(std::span<const char* const> argv) {
    CliArgs args;
    for (std::size_t i = 1; i < argv.size(); ++i) {
        const std::string_view arg(argv[i]);
        const bool hasNext = i + 1 < argv.size();
        if (arg == "--bench") {
            args.bench = true;
        } else if (arg == "--validation") {
            args.validation = true;
        } else if (arg == "--size" && hasNext) {
            args.size = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--steps" && hasNext) {
            args.steps = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--quality" && hasNext) {
            args.quality = parseQuality(argv[++i]);
        } else if (arg == "--shader-dir" && hasNext) {
            args.shaderDir = argv[++i];
        } else if (arg == "--encode" && hasNext) {
            args.encodeOut = argv[++i];
        } else if (arg == "--in" && hasNext) {
            args.inputs.emplace_back(argv[++i]);
        } else {
            return std::nullopt;
        }
    }
    if (!args.bench && (args.encodeOut.empty() || args.inputs.empty())) {
        return std::nullopt;
    }
    return args;
}

std::optional<std::vector<unsigned char>> readFileBytes(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::nullopt;
    }
    return std::vector<unsigned char>(std::istreambuf_iterator<char>(file),
                                      std::istreambuf_iterator<char>());
}

std::optional<LoadedTextureSet> loadInputImages(std::span<const std::string> paths) {
    LoadedTextureSet set;
    std::vector<std::vector<unsigned char>> loaded;
    std::vector<std::uint32_t> comps;

    for (const std::string& path : paths) {
        const auto raw = readFileBytes(path);
        if (!raw || raw->empty()) {
            std::cerr << std::format("Failed to read file: {}\n", path);
            return std::nullopt;
        }
        int w = 0;
        int h = 0;
        int c = 0;
        unsigned char* data =
            stbi_load_from_memory(raw->data(), static_cast<int>(raw->size()), &w, &h, &c, 0);
        if (data == nullptr || w <= 0 || h <= 0 || c <= 0) {
            std::cerr << std::format("Failed to decode image: {}\n", path);
            return std::nullopt;
        }
        const auto uw = static_cast<std::uint32_t>(w);
        const auto uh = static_cast<std::uint32_t>(h);
        const auto uc = static_cast<std::uint32_t>(c);
        if (loaded.empty()) {
            set.width = uw;
            set.height = uh;
        } else if (uw != set.width || uh != set.height) {
            stbi_image_free(data);
            std::cerr << "All input maps must share the same extent\n";
            return std::nullopt;
        }
        const std::span<const unsigned char> span(data, std::size_t{uw} * uh * uc);
        loaded.emplace_back(span.begin(), span.end());
        comps.push_back(uc);
        set.channels += uc;
        stbi_image_free(data);
    }

    if (set.channels > tsnc::kOutputDim) {
        std::cerr << std::format("Total input channels ({}) exceed maximum {}\n", set.channels,
                                 tsnc::kOutputDim);
        return std::nullopt;
    }

    const std::size_t pixelCount = std::size_t{set.width} * set.height;
    set.pixels.resize(pixelCount * set.channels);
    std::uint32_t chOffset = 0;
    for (std::size_t img = 0; img < loaded.size(); ++img) {
        const std::uint32_t c = comps[img];
        for (std::size_t p = 0; p < pixelCount; ++p) {
            for (std::uint32_t k = 0; k < c; ++k) {
                set.pixels[(p * set.channels) + chOffset + k] =
                    static_cast<float>(loaded[img][(p * c) + k]) / 255.0F;
            }
        }
        chOffset += c;
    }
    return set;
}

bool writeAssetFile(const std::string& path, const tsnc::TsncAsset& asset) {
    auto blob = tsnc::serializeAsset(asset);
    if (!blob) {
        std::cerr << std::format("Serialize failed: {}\n", blob.error().message);
        return false;
    }
    std::ofstream file(path, std::ios::binary);
    for (const std::uint8_t byte : *blob) {
        file.put(static_cast<char>(byte));
    }
    return static_cast<bool>(file);
}

int evaluateDecoders(tsnc::TsncCodec& codec, const tsnc::TsncAsset& asset,
                     std::span<const float> reference) {
    auto decFma = codec.decode(asset, tsnc::DecodeBackend::Fma, 0.0F, 20U);
    if (!decFma) {
        std::cerr << std::format("FMA decode failed: {}\n", decFma.error().message);
        return 1;
    }
    const tsnc::QualityMetrics fmaMetrics =
        tsnc::computeMetrics(reference, decFma->pixels, asset.channelCount);
    std::cout << std::format("FMA  decode: {:.3f} ms | PSNR={:.2f} dB | RMSE={:.4f}\n",
                             decFma->gpuDecodeMs, fmaMetrics.overallPsnrDb, fmaMetrics.overallRmse);

    if (codec.supportsCooperativeMatrix()) {
        auto decWmma = codec.decode(asset, tsnc::DecodeBackend::CooperativeMatrix, 0.0F, 20U);
        if (!decWmma) {
            std::cerr << std::format("WMMA decode failed: {}\n", decWmma.error().message);
            return 1;
        }
        const tsnc::QualityMetrics wmmaMetrics =
            tsnc::computeMetrics(reference, decWmma->pixels, asset.channelCount);
        const tsnc::QualityMetrics parity =
            tsnc::computeMetrics(decFma->pixels, decWmma->pixels, asset.channelCount);
        std::cout << std::format(
            "WMMA decode: {:.3f} ms | PSNR={:.2f} dB | RMSE={:.4f} (vs FMA RMSE={:.5f})\n",
            decWmma->gpuDecodeMs, wmmaMetrics.overallPsnrDb, wmmaMetrics.overallRmse,
            parity.overallRmse);
    }
    return 0;
}

int runApp(std::span<const char* const> argv) {
    const auto args = parseArgs(argv);
    if (!args) {
        printUsage();
        return 1;
    }

    auto device = rhi::Device::create(
        rhi::DeviceDesc{.applicationName = "kagami_tsnc",
                        .validation = args->validation ? rhi::ValidationMode::Synchronization
                                                       : rhi::ValidationMode::Off,
                        .presentation = false});
    if (!device) {
        std::cerr << std::format("Failed to create Vulkan device: {}\n", device.error().message);
        return 1;
    }
    std::cout << std::format("Adapter: {} (cooperativeMatrix={})\n", (*device)->adapter().name,
                             (*device)->optionalFeatures().cooperativeMatrix ? "yes" : "no");

    auto codec = tsnc::TsncCodec::create(**device, args->shaderDir);
    if (!codec) {
        std::cerr << std::format("Failed to initialize TSNC codec: {}\n", codec.error().message);
        return 1;
    }

    LoadedTextureSet set;
    if (args->bench) {
        set.width = args->size;
        set.height = args->size;
        set.channels = 9U;
        set.pixels = makeSyntheticPbr(args->size, args->size);
    } else {
        auto loaded = loadInputImages(args->inputs);
        if (!loaded) {
            return 1;
        }
        set = std::move(*loaded);
    }

    const tsnc::TextureSetInput input{.width = set.width,
                                      .height = set.height,
                                      .channelCount = set.channels,
                                      .pixels = set.pixels};
    const tsnc::EncodeOptions opts{.quality = args->quality, .steps = args->steps};
    auto encoded = (*codec)->encode(input, opts);
    if (!encoded) {
        std::cerr << std::format("Encode failed: {}\n", encoded.error().message);
        return 1;
    }

    const std::size_t rawBytes = std::size_t{set.width} * set.height * set.channels;
    const std::size_t bc7EstBytes =
        std::size_t{set.width} * set.height * ((set.channels + 3U) / 4U);
    const std::size_t ktsncBytes = encoded->asset.payloadBytes();
    const double bpp = (static_cast<double>(ktsncBytes) * 8.0) /
                       static_cast<double>(std::size_t{set.width} * set.height);
    std::cout << std::format(
        "Encoded {}x{}x{}ch in {:.2f}s | .ktsnc: {:.2f} KiB ({:.2f} bpp, {:.2f}x vs raw8, "
        "{:.1f}% smaller vs BC7)\n",
        set.width, set.height, set.channels, encoded->encodeSeconds,
        static_cast<double>(ktsncBytes) / 1024.0, bpp,
        static_cast<double>(rawBytes) / static_cast<double>(ktsncBytes),
        (1.0 - (static_cast<double>(ktsncBytes) / static_cast<double>(bc7EstBytes))) * 100.0);

    if (!args->encodeOut.empty() && !writeAssetFile(args->encodeOut, encoded->asset)) {
        return 1;
    }
    if (evaluateDecoders(**codec, encoded->asset, set.pixels) != 0) {
        return 1;
    }
    if (args->validation && (*device)->validationMessageCount() > 0) {
        for (const rhi::ValidationMessage& msg : (*device)->takeValidationMessages()) {
            std::cerr << std::format("[VALIDATION] {}: {}\n", msg.messageId, msg.text);
        }
        return 1;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        return runApp(std::span<const char* const>(argv, static_cast<std::size_t>(argc)));
    } catch (const std::exception& e) {
        std::cerr << "Unhandled exception: " << e.what() << '\n';
        return 1;
    } catch (...) {
        std::cerr << "Unhandled unknown exception\n";
        return 1;
    }
}

// SPDX-License-Identifier: Apache-2.0
#include "cook_texture.hpp"

#include <kagami/core/assert.hpp>

#include <cmp_core.h>
#include <stb_image.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace kagami::cooker {
namespace {

using runtime::Ktx2Image;
using runtime::TextureFormat;

/// CMP_Core quality in [0, 1]; 0.1 keeps BC7 cooking of 2K textures in seconds.
constexpr float kBc7Quality = 0.1F;
constexpr float kBc6Quality = 0.1F;
constexpr std::uint32_t kBlock = 4;
constexpr std::size_t kBlockBytes = 16;

[[nodiscard]] float srgbToLinear(std::uint8_t value) {
    const float c = static_cast<float>(value) / 255.0F;
    return c <= 0.04045F ? c / 12.92F : std::pow((c + 0.055F) / 1.055F, 2.4F);
}

[[nodiscard]] std::uint8_t linearToSrgb(float value) {
    const float c = std::clamp(value, 0.0F, 1.0F);
    const float s = c <= 0.0031308F ? c * 12.92F : (1.055F * std::pow(c, 1.0F / 2.4F)) - 0.055F;
    return static_cast<std::uint8_t>(std::lround(s * 255.0F));
}

/// 8-bit <-> linear conversion; alpha is always linear.
struct TexelCodec {
    bool srgb = false;
    std::array<float, 256> decode{};

    explicit TexelCodec(bool isSrgb) : srgb(isSrgb) {
        for (std::uint32_t i = 0; i < decode.size(); ++i) {
            decode.at(i) =
                srgb ? srgbToLinear(static_cast<std::uint8_t>(i)) : static_cast<float>(i) / 255.0F;
        }
    }
    [[nodiscard]] float toLinear(std::uint8_t v, std::uint32_t channel) const {
        return channel == 3 ? static_cast<float>(v) / 255.0F : decode.at(v);
    }
    [[nodiscard]] std::uint8_t fromLinear(float v, std::uint32_t channel) const {
        if (srgb && channel != 3) {
            return linearToSrgb(v);
        }
        return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0F, 1.0F) * 255.0F));
    }
};

struct Extent {
    std::uint32_t width;
    std::uint32_t height;
    [[nodiscard]] Extent next() const {
        return {std::max(width / 2, 1U), std::max(height / 2, 1U)};
    }
    [[nodiscard]] std::uint32_t blocksX() const { return (width + kBlock - 1) / kBlock; }
    [[nodiscard]] std::uint32_t blocksY() const { return (height + kBlock - 1) / kBlock; }
};

/// The four source taps of a 2x2 box filter (odd edges clamp).
[[nodiscard]] std::array<std::size_t, 4> taps(Extent src, std::uint32_t x, std::uint32_t y) {
    const std::size_t x0 = 2 * std::size_t{x};
    const std::size_t y0 = 2 * std::size_t{y};
    const std::size_t x1 = std::min<std::size_t>(x0 + 1, src.width - 1);
    const std::size_t y1 = std::min<std::size_t>(y0 + 1, src.height - 1);
    return {(y0 * src.width) + x0, (y0 * src.width) + x1, (y1 * src.width) + x0,
            (y1 * src.width) + x1};
}

[[nodiscard]] std::vector<std::uint8_t> downsample(const std::vector<std::uint8_t>& src,
                                                   Extent extent, const TexelCodec& codec) {
    const Extent dst = extent.next();
    std::vector<std::uint8_t> out(std::size_t{dst.width} * dst.height * 4);
    for (std::uint32_t y = 0; y < dst.height; ++y) {
        for (std::uint32_t x = 0; x < dst.width; ++x) {
            for (std::uint32_t c = 0; c < 4; ++c) {
                float sum = 0.0F;
                for (const std::size_t tap : taps(extent, x, y)) {
                    sum += codec.toLinear(src[(tap * 4) + c], c);
                }
                out[(((std::size_t{y} * dst.width) + x) * 4) + c] =
                    codec.fromLinear(sum * 0.25F, c);
            }
        }
    }
    return out;
}

[[nodiscard]] std::vector<float> downsample(const std::vector<float>& src, Extent extent) {
    const Extent dst = extent.next();
    std::vector<float> out(std::size_t{dst.width} * dst.height * 3);
    for (std::uint32_t y = 0; y < dst.height; ++y) {
        for (std::uint32_t x = 0; x < dst.width; ++x) {
            for (std::uint32_t c = 0; c < 3; ++c) {
                float sum = 0.0F;
                for (const std::size_t tap : taps(extent, x, y)) {
                    sum += src[(tap * 3) + c];
                }
                out[(((std::size_t{y} * dst.width) + x) * 3) + c] = sum * 0.25F;
            }
        }
    }
    return out;
}

/// Encodes every 4x4 block of a level; `encode(x, y, out)` fills one block.
template <typename EncodeBlock>
[[nodiscard]] std::vector<std::byte> encodeLevel(Extent extent, JobSystem* jobs,
                                                 const EncodeBlock& encode) {
    std::vector<std::byte> out(std::size_t{extent.blocksX()} * extent.blocksY() * kBlockBytes);
    const auto rows = [&](std::uint32_t begin, std::uint32_t end) {
        for (std::uint32_t by = begin; by < end; ++by) {
            for (std::uint32_t bx = 0; bx < extent.blocksX(); ++bx) {
                const std::size_t index = (std::size_t{by} * extent.blocksX()) + bx;
                encode(bx, by, std::span(out).subspan(index * kBlockBytes, kBlockBytes));
            }
        }
    };
    if (jobs == nullptr) {
        rows(0, extent.blocksY());
    } else {
        jobs->parallelFor(extent.blocksY(), 1, rows);
    }
    return out;
}

struct Bc7Options {
    void* options = nullptr;
    Bc7Options() {
        CreateOptionsBC7(&options);
        SetQualityBC7(options, kBc7Quality);
    }
    ~Bc7Options() { DestroyOptionsBC7(options); }
    Bc7Options(const Bc7Options&) = delete;
    Bc7Options& operator=(const Bc7Options&) = delete;
    Bc7Options(Bc7Options&&) = delete;
    Bc7Options& operator=(Bc7Options&&) = delete;
};

struct Bc6Options {
    void* options = nullptr;
    Bc6Options() {
        CreateOptionsBC6(&options);
        SetQualityBC6(options, kBc6Quality);
        SetSignedBC6(options, false);
    }
    ~Bc6Options() { DestroyOptionsBC6(options); }
    Bc6Options(const Bc6Options&) = delete;
    Bc6Options& operator=(const Bc6Options&) = delete;
    Bc6Options(Bc6Options&&) = delete;
    Bc6Options& operator=(Bc6Options&&) = delete;
};

struct StbiDeleter {
    void operator()(void* pixels) const noexcept { stbi_image_free(pixels); }
};

/// stb_image takes the size of its input as an int.
[[nodiscard]] Result<void> checkSize(std::span<const std::byte> encoded) {
    if (encoded.empty() ||
        encoded.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return makeError(ErrorCode::InvalidArgument, "texture source is empty or oversized");
    }
    return {};
}

} // namespace

std::uint16_t toHalf(float value) {
    constexpr float kMaxHalf = 65504.0F;
    const float clamped = std::isfinite(value) ? std::clamp(value, 0.0F, kMaxHalf) : 0.0F;
    const auto bits = std::bit_cast<std::uint32_t>(clamped);
    const auto exponent = static_cast<std::int32_t>((bits >> 23U) & 0xFFU) - 127 + 15;
    const std::uint32_t mantissa = bits & 0x7FFFFFU;
    if (exponent <= 0) { // Subnormal half (or zero).
        if (exponent < -10) {
            return 0;
        }
        const std::uint32_t full = mantissa | 0x800000U;
        const auto shift = static_cast<std::uint32_t>(14 - exponent);
        std::uint32_t half = full >> shift;
        const std::uint32_t rest = full & ((1U << shift) - 1U);
        const std::uint32_t halfway = 1U << (shift - 1U);
        if (rest > halfway || (rest == halfway && (half & 1U) != 0)) {
            ++half;
        }
        return static_cast<std::uint16_t>(half);
    }
    std::uint32_t half = (static_cast<std::uint32_t>(exponent) << 10U) | (mantissa >> 13U);
    const std::uint32_t rest = mantissa & 0x1FFFU;
    if (rest > 0x1000U || (rest == 0x1000U && (half & 1U) != 0)) {
        ++half; // May carry into the exponent, which is the correctly rounded result.
    }
    return static_cast<std::uint16_t>(half);
}

Ktx2Image encodeRgba8(std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgba,
                      TextureRole role, JobSystem* jobs) {
    KAGAMI_ASSERT(role != TextureRole::Hdr, "encodeRgba8 takes LDR roles only");
    KAGAMI_ASSERT(rgba.size() == std::size_t{width} * height * 4, "RGBA8 size mismatch");
    const bool srgb = role == TextureRole::Color;
    const TexelCodec codec(srgb);
    const Bc7Options options;
    Ktx2Image image{.format = srgb ? TextureFormat::Bc7Srgb : TextureFormat::Bc7Unorm,
                    .width = width,
                    .height = height};
    std::vector<std::uint8_t> level(rgba.begin(), rgba.end());
    Extent extent{width, height};
    while (true) {
        image.levels.push_back(encodeLevel(
            extent, jobs, [&](std::uint32_t bx, std::uint32_t by, std::span<std::byte> out) {
                std::array<std::uint8_t, 64> block{};
                for (std::uint32_t y = 0; y < kBlock; ++y) {
                    for (std::uint32_t x = 0; x < kBlock; ++x) {
                        const std::size_t sx = std::min((bx * kBlock) + x, extent.width - 1);
                        const std::size_t sy = std::min((by * kBlock) + y, extent.height - 1);
                        std::copy_n(&level[((sy * extent.width) + sx) * 4], 4,
                                    &block.at(((std::size_t{y} * kBlock) + x) * 4));
                    }
                }
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): CMP_Core API.
                auto* const dst = reinterpret_cast<unsigned char*>(out.data());
                CompressBlockBC7(block.data(), kBlock * 4, dst, options.options);
            }));
        if (extent.width == 1 && extent.height == 1) {
            break;
        }
        level = downsample(level, extent, codec);
        extent = extent.next();
    }
    return image;
}

Ktx2Image encodeRgbFloat(std::uint32_t width, std::uint32_t height, std::span<const float> rgb,
                         JobSystem* jobs) {
    KAGAMI_ASSERT(rgb.size() == std::size_t{width} * height * 3, "RGB float size mismatch");
    const Bc6Options options;
    Ktx2Image image{.format = TextureFormat::Bc6hUfloat, .width = width, .height = height};
    std::vector<float> level(rgb.begin(), rgb.end());
    std::ranges::transform(level, level.begin(), [](float value) {
        return std::isfinite(value) ? std::clamp(value, 0.0F, 65504.0F) : 0.0F;
    });
    Extent extent{width, height};
    while (true) {
        image.levels.push_back(encodeLevel(
            extent, jobs, [&](std::uint32_t bx, std::uint32_t by, std::span<std::byte> out) {
                std::array<std::uint16_t, 48> block{};
                for (std::uint32_t y = 0; y < kBlock; ++y) {
                    for (std::uint32_t x = 0; x < kBlock; ++x) {
                        const std::size_t sx = std::min((bx * kBlock) + x, extent.width - 1);
                        const std::size_t sy = std::min((by * kBlock) + y, extent.height - 1);
                        for (std::size_t c = 0; c < 3; ++c) {
                            block.at((((std::size_t{y} * kBlock) + x) * 3) + c) =
                                toHalf(level[(((sy * extent.width) + sx) * 3) + c]);
                        }
                    }
                }
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): CMP_Core API.
                auto* const dst = reinterpret_cast<unsigned char*>(out.data());
                CompressBlockBC6(block.data(), kBlock * 3, dst, options.options);
            }));
        if (extent.width == 1 && extent.height == 1) {
            break;
        }
        level = downsample(level, extent);
        extent = extent.next();
    }
    return image;
}

Result<HdrPixels> decodeHdr(std::span<const std::byte> encoded) {
    if (auto sized = checkSize(encoded); !sized) {
        return std::unexpected(sized.error());
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): stb_image takes stbi_uc*.
    const auto* bytes = reinterpret_cast<const stbi_uc*>(encoded.data());
    const auto size = static_cast<int>(encoded.size());
    if (stbi_is_hdr_from_memory(bytes, size) == 0) {
        return makeError(ErrorCode::InvalidArgument, "HDR textures must be Radiance .hdr files");
    }
    int width = 0;
    int height = 0;
    int channels = 0;
    const std::unique_ptr<float, StbiDeleter> pixels(
        stbi_loadf_from_memory(bytes, size, &width, &height, &channels, 3));
    if (pixels == nullptr) {
        return makeError(ErrorCode::InvalidArgument,
                         std::string("texture decode failed: ") + stbi_failure_reason());
    }
    const std::size_t count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    const std::span<const float> rgb(pixels.get(), count * 3);
    return HdrPixels{.width = static_cast<std::uint32_t>(width),
                     .height = static_cast<std::uint32_t>(height),
                     .rgb = {rgb.begin(), rgb.end()}};
}

Result<Ktx2Image> cookTexture(std::span<const std::byte> encoded, TextureRole role,
                              JobSystem* jobs) {
    if (role == TextureRole::Hdr) {
        return decodeHdr(encoded).transform([&](const HdrPixels& pixels) {
            return encodeRgbFloat(pixels.width, pixels.height, pixels.rgb, jobs);
        });
    }
    if (auto sized = checkSize(encoded); !sized) {
        return std::unexpected(sized.error());
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): stb_image takes stbi_uc*.
    const auto* bytes = reinterpret_cast<const stbi_uc*>(encoded.data());
    const auto size = static_cast<int>(encoded.size());
    if (stbi_is_hdr_from_memory(bytes, size) != 0) {
        return makeError(ErrorCode::InvalidArgument, "LDR textures must be PNG or JPEG");
    }
    int width = 0;
    int height = 0;
    int channels = 0;
    const std::unique_ptr<stbi_uc, StbiDeleter> pixels(
        stbi_load_from_memory(bytes, size, &width, &height, &channels, 4));
    if (pixels == nullptr) {
        return makeError(ErrorCode::InvalidArgument,
                         std::string("texture decode failed: ") + stbi_failure_reason());
    }
    const std::size_t count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    return encodeRgba8(static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                       std::span(pixels.get(), count * 4), role, jobs);
}

} // namespace kagami::cooker

// SPDX-License-Identifier: Apache-2.0
#include "denoiser_dump.hpp"

#include <kagami/core/log.hpp>
#include <kagami/core/random.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <format>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace kagami::mirror0 {
namespace {

constexpr std::size_t kDataAlignment = 64;
/// Pre-exposed radiance is clamped like the denoiser signals (docs/rendering.md §6.1).
constexpr float kMaxSignal = 6e4F;

/// IEEE binary16 bit pattern of `value`, rounded to nearest even.
[[nodiscard]] std::uint16_t toHalf(float value) {
    const auto bits = std::bit_cast<std::uint32_t>(value);
    const std::uint32_t sign = (bits >> 16U) & 0x8000U;
    const std::uint32_t magnitude = bits & 0x7FFF'FFFFU;
    if (magnitude >= 0x7F80'0000U) { // Inf and NaN (NaN keeps a quiet payload bit).
        return static_cast<std::uint16_t>(sign | 0x7C00U |
                                          (magnitude > 0x7F80'0000U ? 0x0200U : 0U));
    }
    if (magnitude >= 0x477F'F000U) { // At least 65520: rounds to Inf.
        return static_cast<std::uint16_t>(sign | 0x7C00U);
    }
    if (magnitude < 0x3880'0000U) { // Below 2^-14: a subnormal half; the scaling is exact.
        const float scaled = std::bit_cast<float>(magnitude) * 0x1.0p24F;
        return static_cast<std::uint16_t>(sign |
                                          static_cast<std::uint32_t>(std::nearbyint(scaled)));
    }
    std::uint32_t half = (magnitude - 0x3800'0000U) >> 13U; // Rebias the exponent by 112.
    const std::uint32_t rest = magnitude & 0x1FFFU;
    if (rest > 0x1000U || (rest == 0x1000U && (half & 1U) != 0U)) {
        ++half;
    }
    return static_cast<std::uint16_t>(sign | half);
}

[[nodiscard]] std::uint64_t fnv1a(std::string_view text) {
    std::uint64_t hash = 0xCBF2'9CE4'8422'2325ULL;
    for (const char c : text) {
        hash = (hash ^ static_cast<unsigned char>(c)) * 0x100'0000'01B3ULL;
    }
    return hash;
}

template <typename T>
[[nodiscard]] constexpr std::string_view dtypeName() {
    if constexpr (std::is_same_v<T, std::uint16_t>) {
        return "float16"; // Halves travel as their bit patterns.
    } else if constexpr (std::is_same_v<T, float>) {
        return "float32";
    } else if constexpr (std::is_same_v<T, std::uint32_t>) {
        return "uint32";
    } else {
        static_assert(std::is_same_v<T, std::uint8_t>);
        return "uint8";
    }
}

struct Region {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

/// One .kdn file being assembled: planar channels in `region` of a `stride`-wide image.
class Kdn {
public:
    Kdn(Region region, std::uint32_t stride) : region_(region), stride_(stride) {}

    /// Appends one channel; `texel(i)` returns the value at image pixel index i.
    template <typename T, typename F>
    void add(std::string_view name, F texel) {
        data_.resize((data_.size() + 7) & ~std::size_t{7});
        planes_ += std::format(R"({}{{"name": "{}", "dtype": "{}", "offset": {}}})",
                               planes_.empty() ? "" : ", ", name, dtypeName<T>(), data_.size());
        for (std::uint32_t row = region_.y; row < region_.y + region_.height; ++row) {
            for (std::uint32_t column = region_.x; column < region_.x + region_.width; ++column) {
                const T value = texel((std::size_t{row} * stride_) + column);
                const auto bytes = std::bit_cast<std::array<std::byte, sizeof(T)>>(value);
                data_.insert(data_.end(), bytes.begin(), bytes.end());
            }
        }
    }

    /// Writes `header` (a JSON object without its closing brace) with the plane table, padded
    /// with spaces to a 64-byte boundary and ended by a newline, then the planes.
    [[nodiscard]] Result<void> write(const std::filesystem::path& path, std::string header) const {
        header += std::format(R"(, "planes": [{}]}})", planes_);
        const std::size_t padded =
            (header.size() + 1 + kDataAlignment - 1) / kDataAlignment * kDataAlignment;
        header.resize(padded - 1, ' ');
        header += '\n';
        std::vector<std::byte> file(header.size() + data_.size());
        std::memcpy(file.data(), header.data(), header.size());
        std::ranges::copy(data_, file.begin() + static_cast<std::ptrdiff_t>(header.size()));
        return platform::writeFileAtomic(path.string(), file);
    }

private:
    Region region_;
    std::uint32_t stride_;
    std::string planes_;
    std::vector<std::byte> data_;
};

/// RGBA f16 planes of the denoiser readback with their channel names.
struct HalfPlane {
    std::vector<std::uint16_t> renderer::DenoiserReadback::* plane;
    std::string_view name;
    std::array<std::string_view, 4> channels;
};

constexpr std::array<std::string_view, 4> kRgbHit{"r", "g", "b", "hit_distance"};
constexpr std::array<std::string_view, 4> kRgb{"r", "g", "b", ""};
constexpr std::array<std::string_view, 4> kRgbSigma{"r", "g", "b", "sigma"};

constexpr std::array kHalfPlanes{
    HalfPlane{&renderer::DenoiserReadback::diffuse, "diffuse", kRgbHit},
    HalfPlane{&renderer::DenoiserReadback::specular, "specular", kRgbHit},
    HalfPlane{&renderer::DenoiserReadback::direct, "direct", kRgb},
    HalfPlane{&renderer::DenoiserReadback::diffuseAlbedo, "diffuse_albedo", kRgb},
    HalfPlane{&renderer::DenoiserReadback::specularAlbedo, "specular_albedo", kRgb},
    HalfPlane{&renderer::DenoiserReadback::emission, "emission", kRgb},
    HalfPlane{&renderer::DenoiserReadback::normal, "normal", {"x", "y", "z", "roughness"}},
    HalfPlane{&renderer::DenoiserReadback::temporalDiffuse, "temporal_diffuse", kRgbSigma},
    HalfPlane{&renderer::DenoiserReadback::temporalSpecular, "temporal_specular", kRgbSigma},
    HalfPlane{&renderer::DenoiserReadback::temporalDirect, "temporal_direct", kRgbSigma},
    HalfPlane{&renderer::DenoiserReadback::filteredDiffuse, "filtered_diffuse", kRgbSigma},
    HalfPlane{&renderer::DenoiserReadback::filteredSpecular, "filtered_specular", kRgbSigma},
    HalfPlane{&renderer::DenoiserReadback::filteredDirect, "filtered_direct", kRgbSigma},
    HalfPlane{&renderer::DenoiserReadback::fast,
              "fast",
              {"diffuse_luminance", "diffuse_hit_distance", "specular_luminance",
               "specular_hit_distance"}}};

void addPlanes(Kdn& kdn, const renderer::FrameReadback& temporal,
               const renderer::FrameReadback& converge, float exposure, bool display) {
    const renderer::DenoiserReadback& d = temporal.denoiser;
    for (const HalfPlane& p : kHalfPlanes) {
        const std::vector<std::uint16_t>& texels = d.*p.plane;
        for (std::size_t c = 0; c < 4; ++c) {
            if (p.channels.at(c).empty()) {
                continue;
            }
            kdn.add<std::uint16_t>(std::format("{}.{}", p.name, p.channels.at(c)),
                                   [&](std::size_t i) { return texels[(i * 4) + c]; });
        }
    }
    // Float32: camera-relative positions reach hundreds of meters, where f16 steps are 0.25 m.
    for (std::size_t c = 0; c < 4; ++c) {
        constexpr std::array<std::string_view, 4> kPosition{"x", "y", "z", "distance"};
        kdn.add<float>(std::format("position.{}", kPosition.at(c)),
                       [&](std::size_t i) { return d.position[(i * 4) + c]; });
    }
    for (std::size_t c = 0; c < 2; ++c) {
        kdn.add<std::uint16_t>(c == 0 ? "motion.x" : "motion.y",
                               [&](std::size_t i) { return toHalf(d.motion[(i * 2) + c]); });
    }
    kdn.add<std::uint32_t>("instance", [&](std::size_t i) { return d.visibility[i * 2]; });
    const auto exposed = [&](const std::vector<float>& radiance, std::size_t i, std::size_t c) {
        return toHalf(std::min(radiance[(i * 4) + c] * exposure, kMaxSignal));
    };
    // `target` precedes aerial perspective and fog, as the remodulated denoiser output does;
    // `target_final` is the Converge output that `output` is compared with.
    for (const auto& [name, radiance] :
         {std::pair{std::string_view{"output"}, &temporal.radiance},
          std::pair{std::string_view{"target"}, &converge.accumulated},
          std::pair{std::string_view{"target_final"}, &converge.radiance}}) {
        for (std::size_t c = 0; c < 3; ++c) {
            kdn.add<std::uint16_t>(std::format("{}.{}", name, kRgb.at(c)),
                                   [&](std::size_t i) { return exposed(*radiance, i, c); });
        }
    }
    if (!display) {
        return;
    }
    // An SDR display word packs R | G << 8 | B << 16 | A << 24.
    for (const auto& [name, source] : {std::pair{std::string_view{"display_output"}, &temporal},
                                       std::pair{std::string_view{"display_target"}, &converge}}) {
        for (std::size_t c = 0; c < 3; ++c) {
            kdn.add<std::uint8_t>(std::format("{}.{}", name, kRgb.at(c)), [&](std::size_t i) {
                return static_cast<std::uint8_t>(source->display[i] >> (8U * c));
            });
        }
    }
}

} // namespace

DenoiserDump::DenoiserDump(DumpView view, renderer::FrameReadback converge)
    : view_(std::move(view)), converge_(std::move(converge)) {
    Pcg32 random(view_.seed, fnv1a(view_.scene));
    for (auto& [x, y] : crops_) {
        x = random.nextBounded(converge_.width - kDumpCropSize + 1);
        y = random.nextBounded(converge_.height - kDumpCropSize + 1);
    }
}

Result<DenoiserDump> DenoiserDump::create(DumpView view, renderer::FrameReadback converge) {
    if (converge.width < kDumpCropSize || converge.height < kDumpCropSize ||
        converge.radiance.empty() || converge.accumulated.empty() || converge.display.empty()) {
        return makeError(ErrorCode::InvalidArgument,
                         "denoiser dump: the Converge capture lacks a radiance or display plane");
    }
    std::error_code error;
    std::filesystem::create_directories(view.dir, error);
    if (error) {
        return makeError(ErrorCode::Io,
                         "cannot create " + view.dir.string() + ": " + error.message());
    }
    return DenoiserDump(std::move(view), std::move(converge));
}

Result<void> DenoiserDump::write(std::uint32_t frame,
                                 const renderer::FrameReadback& temporal) const {
    const float exposure = 1.0F / (1.2F * std::exp2(view_.ev100));
    // Converge renders the frozen world at the scene camera, the pose of the last pan frame.
    const bool targetMatches = !view_.animate && (view_.panRate == 0.0F || frame == view_.frames);
    const auto header = [&](Region r) {
        return std::format(
            R"({{"format": "kagami-kdn", "version": 2, "layout": "planar", "byte_order": "little", )"
            R"("data_alignment": {}, "scene": "{}", "frame": {}, "frames": {}, "seed": {}, )"
            R"("x": {}, "y": {}, "width": {}, "height": {}, "image_width": {}, )"
            R"("image_height": {}, "ev100": {}, "exposure": {}, "pan_rate": {}, "animate": {}, )"
            R"("target_matches": {}, "vertical_fov": {})",
            kDataAlignment, view_.scene, frame, view_.frames, view_.seed, r.x, r.y, r.width,
            r.height, temporal.width, temporal.height, view_.ev100, exposure, view_.panRate,
            view_.animate, targetMatches, view_.verticalFov);
    };
    for (std::size_t c = 0; c < crops_.size(); ++c) {
        const Region region{.x = crops_.at(c)[0],
                            .y = crops_.at(c)[1],
                            .width = kDumpCropSize,
                            .height = kDumpCropSize};
        Kdn kdn(region, temporal.width);
        addPlanes(kdn, temporal, converge_, exposure, false);
        if (auto written =
                kdn.write(view_.dir / std::format("f{:03}_c{}.kdn", frame, c), header(region));
            !written) {
            return written;
        }
    }
    if (frame != view_.frames) {
        return {};
    }
    const Region full{.width = temporal.width, .height = temporal.height};
    Kdn kdn(full, temporal.width);
    addPlanes(kdn, temporal, converge_, exposure, true);
    if (auto written = kdn.write(view_.dir / std::format("f{:03}_full.kdn", frame), header(full));
        !written) {
        return written;
    }
    logInfo("denoiser dump: wrote {}", view_.dir.string());
    return {};
}

} // namespace kagami::mirror0

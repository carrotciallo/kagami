// SPDX-License-Identifier: Apache-2.0
// Ultra-tier transmission (docs/rendering.md §9.2): dispersion through KHR_materials_dispersion
// glass, one refracted path per channel in real time and one channel per path in the reference.
// Gates: the color fringes a dispersive glass ball puts on neutral stripes match the reference's,
// and the four rough refraction paths bring a rough glass ball closer to the reference than one.

#include "denoise_gate.hpp"
#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::Readback;

constexpr platform::Extent kExtent{.width = 128, .height = 96};

constexpr std::uint32_t kBlock = 4;

/// Chroma (R − B) / (R + G + B) of the radiance averaged over each kBlock² block, 0 where the
/// block is dark. Blocks keep the per-channel sampling noise out of the fringe comparison.
[[nodiscard]] std::vector<double> chroma(const renderer::FrameReadback& r) {
    std::vector<double> out;
    for (std::uint32_t by = 0; by < kExtent.height; by += kBlock) {
        for (std::uint32_t bx = 0; bx < kExtent.width; bx += kBlock) {
            std::array<double, 3> rgb{};
            for (std::uint32_t y = by; y < by + kBlock; ++y) {
                for (std::uint32_t x = bx; x < bx + kBlock; ++x) {
                    const std::size_t i = ((static_cast<std::size_t>(y) * kExtent.width) + x) * 4;
                    for (std::size_t c = 0; c < 3; ++c) {
                        rgb[c] += r.radiance[i + c];
                    }
                }
            }
            const double sum = rgb[0] + rgb[1] + rgb[2];
            out.push_back(sum > 0.05 * kBlock * kBlock ? (rgb[0] - rgb[2]) / sum : 0.0);
        }
    }
    return out;
}

[[nodiscard]] double meanAbsoluteDifference(const std::vector<double>& a,
                                            const std::vector<double>& b) {
    double sum = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        sum += std::abs(a[i] - b[i]);
    }
    return sum / static_cast<double>(a.size());
}

/// Renders a glass ball in front of neutral emissive stripes: every color in the image comes from
/// the glass. Converge frames accumulate 1024 samples, Temporal frames 64.
class StripeScene {
public:
    explicit StripeScene(const renderer::MaterialDesc& glass) {
        const renderer::MeshId quad = f_.addMesh(makeQuad());
        const renderer::MeshId sphere = f_.addMesh(makeSphere(32, 64));
        std::vector<std::byte> rgba;
        constexpr std::uint32_t kSize = 16;
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                const std::byte v{static_cast<std::uint8_t>((x & 1U) != 0U ? 255 : 0)};
                rgba.insert(rgba.end(), {v, v, v, std::byte{255}});
            }
        }
        const std::vector<std::vector<std::byte>> mips{rgba};
        const renderer::ImageId stripes = value(
            f_.renderer->addImage(
                {.width = kSize, .height = kSize, .format = rhi::Format::Rgba8Srgb, .mips = mips}),
            "addImage");
        const renderer::MaterialId wall =
            f_.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                            .emissive = {2.0F, 2.0F, 2.0F},
                            .emissiveImage = stripes});
        const renderer::Placement backdrop = placeAt({0.0, 0.0, -3.0}, {6.0F, 4.0F, 1.0F});
        const renderer::Placement ball = placeAt({0.0, 0.0, -1.6}, {0.45F, 0.45F, 0.45F});
        instances_ = {
            renderer::InstanceDesc{
                .mesh = quad, .material = wall, .current = backdrop, .previous = backdrop},
            renderer::InstanceDesc{.mesh = sphere,
                                   .material = f_.addMaterial(glass),
                                   .current = ball,
                                   .previous = ball}};
    }

    [[nodiscard]] renderer::FrameReadback render(Accumulation mode, bool ultra,
                                                 std::uint32_t frames = 64) const {
        const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 0.0});
        const renderer::FrameDesc frame{.camera = camera,
                                        .previousCamera = camera,
                                        .instances = instances_,
                                        .environment = {.radiance = {0.0F, 0.0F, 0.0F}},
                                        .accumulation = mode,
                                        .ultraTransmission = ultra};
        return f_.render(frame,
                         {.extent = kExtent, .readbacks = Readback::Display | Readback::Radiance},
                         mode == Accumulation::Converge ? 1024 : frames);
    }

private:
    RendererFixture f_;
    std::array<renderer::InstanceDesc, 2> instances_{};
};

[[nodiscard]] double flipAgainst(const renderer::FrameReadback& reference,
                                 const renderer::FrameReadback& test) {
    return meanFlip(displayBytes(reference), displayBytes(test), kExtent.width, kExtent.height);
}

/// Radiance error inside the ball's screen box, relative to the reference's mean there: signed
/// (bias) and absolute.
struct BallError {
    double mean = 0.0;
    double absolute = 0.0;
};

[[nodiscard]] BallError ballError(const renderer::FrameReadback& reference,
                                  const renderer::FrameReadback& test) {
    double total = 0.0;
    BallError e;
    for (std::uint32_t y = 26; y < 70; ++y) {
        for (std::uint32_t x = 44; x < 84; ++x) {
            const std::size_t i = ((static_cast<std::size_t>(y) * kExtent.width) + x) * 4;
            for (std::size_t c = 0; c < 3; ++c) {
                const double d =
                    static_cast<double>(test.radiance[i + c]) - reference.radiance[i + c];
                total += reference.radiance[i + c];
                e.mean += d;
                e.absolute += std::abs(d);
            }
        }
    }
    return {.mean = e.mean / total, .absolute = e.absolute / total};
}

} // namespace

TEST_CASE("M6 dispersion gate: color fringes through a dispersive glass ball") {
    // Very dense flint (V_d = 20) so the fringes span several pixels.
    const StripeScene scene({.metallic = 0.0F,
                             .roughness = 0.0F,
                             .ior = 1.62F,
                             .transmission = 1.0F,
                             .thickness = 1.0F,
                             .dispersion = 1.0F});
    const auto reference = scene.render(Accumulation::Converge, false);
    const auto ultra = scene.render(Accumulation::Temporal, true);
    const auto high = scene.render(Accumulation::Temporal, false);
    const std::vector<double> referenceChroma = chroma(reference);
    const double fringes =
        meanAbsoluteDifference(referenceChroma, std::vector<double>(referenceChroma.size()));
    const double ultraError = meanAbsoluteDifference(chroma(ultra), referenceChroma);
    const double highError = meanAbsoluteDifference(chroma(high), referenceChroma);
    const double flip = flipAgainst(reference, ultra);
    MESSAGE("mean |chroma|: reference " << fringes << "; error Ultra " << ultraError << ", High "
                                        << highError << "; Ultra FLIP " << flip);
    // The reference shows fringes, Ultra reproduces most of them, High (no dispersion) none.
    CHECK(fringes > 0.004);
    CHECK(ultraError < 0.6 * highError);
    CHECK(flip <= 0.05);
}

TEST_CASE("M6 dispersion gate: four rough refraction paths at Ultra") {
    const StripeScene scene({.metallic = 0.0F,
                             .roughness = 0.3F,
                             .ior = 1.5F,
                             .transmission = 1.0F,
                             .thickness = 1.0F});
    const auto reference = scene.render(Accumulation::Converge, false);
    const BallError ultra = ballError(reference, scene.render(Accumulation::Temporal, true, 4));
    const BallError high = ballError(reference, scene.render(Accumulation::Temporal, false, 4));
    MESSAGE("rough glass after 4 frames: mean error Ultra " << ultra.mean << ", High " << high.mean
                                                            << "; |error| Ultra " << ultra.absolute
                                                            << ", High " << high.absolute);
    // Four paths keep the mean and lower the error; the denoiser leaves little of the gain.
    CHECK(std::abs(ultra.mean) <= 0.02);
    CHECK(ultra.absolute < high.absolute);
}

} // namespace kagami::test

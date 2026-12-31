// SPDX-License-Identifier: Apache-2.0
// Denoiser gates D-a (demodulation fidelity) and D-b (antilag), docs/rendering.md §6.3: the
// Temporal path with the engine denoiser at 480x270, scale 1.0, TAAU off, against Converge at
// 4096 frames, LDR-FLIP on the ACES SDR output at fixed exposure. D-c is in
// renderer_specular_test.cpp. Gate T (§7.3) runs TAAU on the D-a view. D-a and D-b also run at
// the sparse GI rates (§5.2.1).

#include "denoise_gate.hpp"
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::test {
namespace {

constexpr std::uint32_t kTexels = 128;

struct GiRateCase {
    renderer::GiRate rate;
    const char* name;
};
constexpr std::array kGiRates{GiRateCase{renderer::GiRate::Full, "full"},
                              GiRateCase{renderer::GiRate::Checkerboard, "checkerboard"},
                              GiRateCase{renderer::GiRate::Quarter, "quarter"}};

/// sRGB RGBA8 checker of 4-texel cells: 32 cells across, magnified on screen so that the point-
/// sampled real-time frame and the jittered reference resolve the same edges.
renderer::ImageId uploadChecker(const RendererFixture& f) {
    std::vector<std::byte> rgba;
    rgba.reserve(std::size_t{kTexels} * kTexels * 4);
    for (std::uint32_t y = 0; y < kTexels; ++y) {
        for (std::uint32_t x = 0; x < kTexels; ++x) {
            const bool light = (((x / 4) + (y / 4)) % 2) == 0;
            const std::array<std::uint8_t, 4> c =
                light ? std::array<std::uint8_t, 4>{230, 220, 200, 255}
                      : std::array<std::uint8_t, 4>{40, 60, 110, 255};
            for (const std::uint8_t v : c) {
                rgba.push_back(std::byte{v});
            }
        }
    }
    const std::vector<std::vector<std::byte>> mips{rgba};
    return value(f.renderer->addImage({.width = kTexels,
                                       .height = kTexels,
                                       .format = rhi::Format::Rgba8Srgb,
                                       .mips = mips,
                                       .name = "checker"}),
                 "addImage");
}

/// Tangent-space normal map of a height field h = a sin(2 pi f u) sin(2 pi f v), 16 bumps across.
renderer::ImageId uploadBumps(const RendererFixture& f) {
    constexpr float kFrequency = 16.0F;
    constexpr float kSlope = 0.6F;
    std::vector<std::byte> rgba;
    rgba.reserve(std::size_t{kTexels} * kTexels * 4);
    for (std::uint32_t y = 0; y < kTexels; ++y) {
        for (std::uint32_t x = 0; x < kTexels; ++x) {
            const float u = 2.0F * kPi * kFrequency * (static_cast<float>(x) + 0.5F) / kTexels;
            const float v = 2.0F * kPi * kFrequency * (static_cast<float>(y) + 0.5F) / kTexels;
            const Vec3 n = normalize(Vec3{-kSlope * std::cos(u) * std::sin(v),
                                          -kSlope * std::sin(u) * std::cos(v), 1.0F});
            for (const float c : {n.x, n.y, n.z}) {
                rgba.push_back(std::byte{
                    static_cast<std::uint8_t>(std::lround(((c * 0.5F) + 0.5F) * 255.0F))});
            }
            rgba.push_back(std::byte{255});
        }
    }
    const std::vector<std::vector<std::byte>> mips{rgba};
    return value(f.renderer->addImage({.width = kTexels,
                                       .height = kTexels,
                                       .format = rhi::Format::Rgba8Unorm,
                                       .mips = mips,
                                       .name = "bumps"}),
                 "addImage");
}

/// Pixels whose 5x5 neighborhood shows only one of `instances`: textured interiors, away from
/// silhouettes, where the Laplacian measures texture detail rather than geometry edges.
std::vector<bool> interiorMask(const std::vector<std::uint32_t>& ids,
                               std::span<const std::uint32_t> instances) {
    const std::size_t w = kGateExtent.width;
    const std::size_t h = kGateExtent.height;
    std::vector<bool> mask(ids.size(), false);
    for (std::size_t y = 2; y + 2 < h; ++y) {
        for (std::size_t x = 2; x + 2 < w; ++x) {
            const std::uint32_t id = ids[(y * w) + x];
            if (std::ranges::find(instances, id) == instances.end()) {
                continue;
            }
            bool same = true;
            for (std::size_t dy = 0; dy < 5 && same; ++dy) {
                for (std::size_t dx = 0; dx < 5 && same; ++dx) {
                    same = ids[((y + dy - 2) * w) + x + dx - 2] == id;
                }
            }
            mask[(y * w) + x] = same;
        }
    }
    return mask;
}

/// Sum of the squared 4-neighbor Laplacian of `l` over `mask`, measured on 4x4 block means. The
/// reference integrates each pixel (jittered primary rays) while the real-time frame point-samples
/// it until M5 adds jitter; on the 4x4 grid that 1-pixel box costs the reference about 5 % of its
/// highest-frequency energy instead of the ~40 % it costs per pixel. Blocks count where all 16
/// pixels and the 4 neighbor blocks lie in `mask`.
double laplacianEnergy(const std::vector<double>& l, const std::vector<bool>& mask) {
    constexpr std::size_t kBlock = 4;
    const std::size_t w = kGateExtent.width / kBlock;
    const std::size_t h = kGateExtent.height / kBlock;
    std::vector<double> means(w * h, 0.0);
    std::vector<bool> inside(w * h, true);
    for (std::size_t i = 0; i < w * h; ++i) {
        for (std::size_t k = 0; k < kBlock * kBlock; ++k) {
            const std::size_t x = ((i % w) * kBlock) + (k % kBlock);
            const std::size_t y = ((i / w) * kBlock) + (k / kBlock);
            const std::size_t pixel = (y * kGateExtent.width) + x;
            means[i] += l[pixel] / (kBlock * kBlock);
            inside[i] = inside[i] && mask[pixel];
        }
    }
    double energy = 0.0;
    for (std::size_t y = 1; y + 1 < h; ++y) {
        for (std::size_t x = 1; x + 1 < w; ++x) {
            const std::size_t i = (y * w) + x;
            if (!inside[i] || !inside[i - 1] || !inside[i + 1] || !inside[i - w] ||
                !inside[i + w]) {
                continue;
            }
            const double lap =
                means[i - 1] + means[i + 1] + means[i - w] + means[i + w] - (4.0 * means[i]);
            energy += lap * lap;
        }
    }
    return energy;
}

/// The D-a view, also gate T's: a checker floor, a normal-mapped wall, and conductor, dielectric
/// and glossy black spheres under a rect light.
struct DetailScene {
    std::array<renderer::InstanceDesc, 5> instances;
    std::array<renderer::LightDesc, 1> lights;
    renderer::CameraDesc camera;

    /// The scene from `view` (previously `previous`); spans point into this object.
    [[nodiscard]] renderer::FrameDesc frame(const renderer::CameraDesc& view,
                                            const renderer::CameraDesc& previous) const {
        return {.camera = view,
                .previousCamera = previous,
                .instances = instances,
                .lights = lights,
                .environment = {.radiance = {3.0F, 3.0F, 3.0F}}};
    }
};

DetailScene makeDetailScene(const RendererFixture& f) {
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MeshId sphere = f.addMesh(makeSphere(32, 64));
    const renderer::ImageId checker = uploadChecker(f);
    const renderer::ImageId bumps = uploadBumps(f);
    const std::array materials{
        f.addMaterial({.metallic = 0.0F, .roughness = 0.7F, .baseColor = checker}),
        f.addMaterial({.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F},
                       .metallic = 0.0F,
                       .roughness = 0.5F,
                       .normal = bumps}),
        // Conductor, dielectric, and glossy black paint. The LLD's clearcoat-on-black-paint view
        // needs the M6 coat lobe; until then the paint is a smooth black dielectric.
        f.addMaterial(
            {.baseColorFactor = {0.95F, 0.75F, 0.4F, 1.0F}, .metallic = 1.0F, .roughness = 0.3F}),
        f.addMaterial(
            {.baseColorFactor = {0.8F, 0.8F, 0.8F, 1.0F}, .metallic = 0.0F, .roughness = 0.4F}),
        f.addMaterial({.baseColorFactor = {0.02F, 0.02F, 0.02F, 1.0F},
                       .metallic = 0.0F,
                       .roughness = 0.08F})};
    const Quat up = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi);
    const std::array<renderer::InstanceDesc, 5> instances{
        renderer::InstanceDesc{.mesh = quad,
                               .material = materials[0],
                               .current = placeAt({0.0, 0.0, -1.0}, {4.0F, 4.0F, 1.0F}, up),
                               .previous = placeAt({0.0, 0.0, -1.0}, {4.0F, 4.0F, 1.0F}, up)},
        renderer::InstanceDesc{.mesh = quad,
                               .material = materials[1],
                               .current = placeAt({0.0, 1.25, -3.0}, {4.0F, 2.5F, 1.0F}),
                               .previous = placeAt({0.0, 1.25, -3.0}, {4.0F, 2.5F, 1.0F})},
        renderer::InstanceDesc{.mesh = sphere,
                               .material = materials[2],
                               .current = placeAt({-0.9, 0.35, -1.2}, {0.35F, 0.35F, 0.35F}),
                               .previous = placeAt({-0.9, 0.35, -1.2}, {0.35F, 0.35F, 0.35F})},
        renderer::InstanceDesc{.mesh = sphere,
                               .material = materials[3],
                               .current = placeAt({0.0, 0.35, -1.6}, {0.35F, 0.35F, 0.35F}),
                               .previous = placeAt({0.0, 0.35, -1.6}, {0.35F, 0.35F, 0.35F})},
        renderer::InstanceDesc{.mesh = sphere,
                               .material = materials[4],
                               .current = placeAt({0.9, 0.35, -1.2}, {0.35F, 0.35F, 0.35F}),
                               .previous = placeAt({0.9, 0.35, -1.2}, {0.35F, 0.35F, 0.35F})}};
    const std::array<renderer::LightDesc, 1> lights{renderer::LightDesc{
        .type = renderer::LightType::Rect,
        .placement =
            placeAt({0.4, 2.2, -0.8}, {}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi)),
        .intensity = 600.0F,
        .size = {0.8F, 0.8F}}};
    renderer::CameraDesc camera = cameraAt({0.0, 1.3, 1.4});
    camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.3F);
    return {.instances = instances, .lights = lights, .camera = camera};
}

} // namespace

TEST_CASE("D-a: demodulated denoising keeps texture and normal-map detail") {
    RendererFixture f;
    const DetailScene scene = makeDetailScene(f);
    const renderer::FrameDesc frame = scene.frame(scene.camera, scene.camera);
    const renderer::FrameTarget target{.extent = kGateExtent};

    const renderer::FrameReadback reference =
        renderConverge(*f.device, *f.renderer, frame, target, kGateReferenceFrames);
    constexpr std::uint32_t kFrame = 32;
    // Every GI rate (docs/rendering.md §5.2.1): gi_upsample must not smear the demodulated detail.
    for (const GiRateCase& rate : kGiRates) {
        // doctest prints a const char* as a pointer.
        const std::string rateName(rate.name);
        CAPTURE(rateName);
        renderer::FrameDesc tier = frame;
        tier.giRate = rate.rate;
        renderer::FrameReadback realtime;
        runTemporal(
            *f.device, *f.renderer, target, kFrame + 1, [&](std::uint32_t) { return tier; },
            [&](std::uint32_t i) {
                return i == kFrame ? renderer::Readback::Radiance | renderer::Readback::Display |
                                         renderer::Readback::Visibility
                                   : renderer::Readback::None;
            },
            [&](std::uint32_t, const renderer::FrameReadback& r) { realtime = r; });

        const auto flip =
            static_cast<float>(meanFlip(displayBytes(reference), displayBytes(realtime),
                                        kGateExtent.width, kGateExtent.height));
        const std::array<std::uint32_t, 2> textured{0, 1};
        const std::vector<bool> mask = interiorMask(pixelInstances(realtime), textured);
        const double ratio = laplacianEnergy(displayLuminance(realtime), mask) /
                             laplacianEnergy(displayLuminance(reference), mask);
        MESSAGE("D-a frame " << kFrame << " (" << rateName << "): mean FLIP " << flip
                             << ", Laplacian-energy ratio " << ratio);
        CHECK(nonFinite(realtime) == 0);
        CHECK(flip <= 0.08F);
        CHECK(ratio >= 0.90);
        CHECK(ratio <= 1.15);
    }
}

// The denoiser works on exposed signals up to kMaxSignal (6e4); second moments and variances must
// not overflow f16 above an exposed luminance of 256. The D-a view at EV 4 keeps every exposed
// value below that; at EV -6 (1024x the exposure) most of the frame exceeds it. Both runs use the
// same seeds and the radiance readback removes the exposure, so the two must agree. Measured
// 2026-12-13 on RADV: 0.70 % with deviation storage, 2.0 % with raw f16 second moments. Since GI
// lost its reservoir reuse it is 1.1 %, all of it darker: single bright samples reach kMaxSignal.
TEST_CASE("Denoiser: the output is exposure-invariant across the f16 moment range") {
    RendererFixture f;
    const DetailScene scene = makeDetailScene(f);
    const renderer::FrameTarget target{.extent = kGateExtent};
    constexpr std::uint32_t kFrame = 32;
    const auto render = [&](float ev100) {
        renderer::CameraDesc camera = scene.camera;
        camera.ev100 = ev100;
        const renderer::FrameDesc frame = scene.frame(camera, camera);
        renderer::FrameReadback last;
        runTemporal(
            *f.device, *f.renderer, target, kFrame + 1, [&](std::uint32_t) { return frame; },
            [&](std::uint32_t i) {
                return i == kFrame ? renderer::Readback::Radiance : renderer::Readback::None;
            },
            [&](std::uint32_t, const renderer::FrameReadback& r) { last = r; });
        return last;
    };
    const renderer::FrameReadback dim = render(4.0F);
    const renderer::FrameReadback bright = render(-6.0F);
    CHECK(nonFinite(bright) == 0);
    double difference = 0.0;
    double total = 0.0;
    for (std::size_t i = 0; i < dim.radiance.size(); i += 4) {
        for (std::size_t c = 0; c < 3; ++c) {
            const double d = dim.radiance[i + c];
            difference += std::abs(bright.radiance[i + c] - d);
            total += d;
        }
    }
    const double relative = difference / total;
    MESSAGE("radiance at EV -6 vs EV 4: relative L1 difference " << relative);
    CHECK(relative < 0.015);
}

namespace {

/// One D-b case: the Temporal sequence switches from `before` to `after` at kSwitch without a
/// history reset; the affected region is where the two references differ by more than 25 %.
struct AntilagResult {
    double error1 = 0.0;
    double error3 = 0.0;
    double error8 = 0.0; ///< |region mean - converged region mean| / |reference step|, 8 frames
                         ///< after the switch.
    float flip3 = 0.0F;
    float flip30 = 0.0F; ///< Mean FLIP against the after-reference, 30 frames after the switch.
    std::size_t nonFinite = 0;
};

constexpr std::uint32_t kSwitch = 64;

AntilagResult runAntilag(const RendererFixture& f, const renderer::FrameDesc& before,
                         const renderer::FrameDesc& after, const renderer::FrameReadback& refBefore,
                         const renderer::FrameReadback& refAfter) {
    const renderer::FrameTarget target{.extent = kGateExtent};
    const std::vector<double> lb = radianceLuminance(refBefore);
    const std::vector<double> la = radianceLuminance(refAfter);
    // The region splits into the pixels that brighten and those that darken, so that a moved
    // light's two halves do not cancel in the step.
    std::array<std::vector<bool>, 2> regions{std::vector<bool>(lb.size()),
                                             std::vector<bool>(lb.size())};
    std::array<std::size_t, 2> counts{};
    for (std::size_t i = 0; i < lb.size(); ++i) {
        const bool changed = std::abs(la[i] - lb[i]) > 0.25 * std::max(la[i], lb[i]);
        const std::size_t side = la[i] > lb[i] ? 0 : 1;
        regions.at(side)[i] = changed;
        counts.at(side) += changed ? 1U : 0U;
    }
    // Sides smaller than 1 % of the frame are dominated by edge pixels; skip them.
    // Lag only: frames 1, 3 and 8 against the same sequence once converged (64 frames after the
    // switch), relative to the reference step. The steady-state bias of the region (filtered shadow
    // edges) is FLIP's and the R gates' business.
    const auto relativeError = [&](const std::vector<double>& sample,
                                   const std::vector<double>& converged) {
        double worst = 0.0;
        for (std::size_t side = 0; side < 2; ++side) {
            if (counts.at(side) * 100 < lb.size()) {
                continue;
            }
            const std::vector<bool>& region = regions.at(side);
            const double step = maskedMean(la, region) - maskedMean(lb, region);
            const double lag = maskedMean(sample, region) - maskedMean(converged, region);
            worst = std::max(worst, std::abs(lag) / std::abs(step));
        }
        return worst;
    };
    AntilagResult result;
    constexpr std::uint32_t kAt8 = kSwitch + 7;
    constexpr std::uint32_t kAt30 = kSwitch + 29;
    constexpr std::uint32_t kConverged = kSwitch + 63;
    std::vector<double> at1;
    std::vector<double> at3;
    std::vector<double> at8;
    runTemporal(
        *f.device, *f.renderer, target, kConverged + 1,
        [&](std::uint32_t i) { return i < kSwitch ? before : after; },
        [&](std::uint32_t i) {
            if (i == kSwitch) {
                return renderer::Readback::Radiance;
            }
            return i == kSwitch + 2 || i == kAt8 || i == kAt30 || i == kConverged
                       ? renderer::Readback::Radiance | renderer::Readback::Display
                       : renderer::Readback::None;
        },
        [&](std::uint32_t i, const renderer::FrameReadback& r) {
            result.nonFinite += nonFinite(r);
            if (i == kSwitch) {
                at1 = radianceLuminance(r);
            } else if (i == kSwitch + 2) {
                at3 = radianceLuminance(r);
                result.flip3 = static_cast<float>(meanFlip(displayBytes(refAfter), displayBytes(r),
                                                           kGateExtent.width, kGateExtent.height));
            } else if (i == kAt8) {
                at8 = radianceLuminance(r);
            } else if (i == kAt30) {
                result.flip30 = static_cast<float>(meanFlip(displayBytes(refAfter), displayBytes(r),
                                                            kGateExtent.width, kGateExtent.height));
            } else {
                const auto converged = radianceLuminance(r);
                result.error1 = relativeError(at1, converged);
                result.error3 = relativeError(at3, converged);
                result.error8 = relativeError(at8, converged);
            }
        });
    return result;
}

/// RMS relative error of `image` that the four neighbors of a pixel do not share.
double grainOf(std::span<const double> image, std::span<const double> reference) {
    constexpr std::size_t kRow = kGateExtent.width;
    double squares = 0.0;
    std::size_t count = 0;
    for (std::size_t i = kRow; i + kRow < reference.size(); ++i) {
        const auto error = [&](std::size_t k) { return (image[k] - reference[k]) / reference[i]; };
        const double grain =
            error(i) - (0.25 * (error(i - 1) + error(i + 1) + error(i - kRow) + error(i + kRow)));
        if (std::abs(grain) < 1.0) { // Not at silhouettes, nor NaN where it is black.
            squares += grain * grain;
            ++count;
        }
    }
    return std::sqrt(squares / static_cast<double>(count));
}

} // namespace

TEST_CASE("D-b: antilag after a light is toggled and moved") {
    RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MeshId sphere = f.addMesh(makeSphere(32, 64));
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F}, .metallic = 0.0F, .roughness = 0.6F});
    const renderer::MaterialId glossy = f.addMaterial(
        {.baseColorFactor = {0.9F, 0.9F, 0.9F, 1.0F}, .metallic = 1.0F, .roughness = 0.25F});
    const Quat up = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi);
    const Quat down = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi);
    const std::array instances{
        renderer::InstanceDesc{.mesh = quad,
                               .material = gray,
                               .current = placeAt({0.0, 0.0, -1.5}, {6.0F, 5.0F, 1.0F}, up),
                               .previous = placeAt({0.0, 0.0, -1.5}, {6.0F, 5.0F, 1.0F}, up)},
        renderer::InstanceDesc{.mesh = quad,
                               .material = gray,
                               .current = placeAt({0.0, 1.5, -3.5}, {6.0F, 3.0F, 1.0F}),
                               .previous = placeAt({0.0, 1.5, -3.5}, {6.0F, 3.0F, 1.0F})},
        renderer::InstanceDesc{.mesh = sphere,
                               .material = glossy,
                               .current = placeAt({0.6, 0.4, -1.8}, {0.4F, 0.4F, 0.4F}),
                               .previous = placeAt({0.6, 0.4, -1.8}, {0.4F, 0.4F, 0.4F})}};
    // A steady dim fill light and the switched light, which moves 1 m along +X.
    const renderer::LightDesc fill{.type = renderer::LightType::Rect,
                                   .placement = placeAt({1.8, 2.4, -1.0}, {}, down),
                                   .intensity = 80.0F,
                                   .size = {0.6F, 0.6F}};
    renderer::LightDesc key{.type = renderer::LightType::Rect,
                            .placement = placeAt({-1.0, 2.0, -1.6}, {}, down),
                            .intensity = 800.0F,
                            .size = {0.5F, 0.5F}};
    const std::array on{fill, key};
    key.placement.position.x += 1.0;
    const std::array moved{fill, key};
    const std::array off{fill};
    renderer::CameraDesc camera = cameraAt({0.0, 1.4, 1.5});
    camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.3F);
    const auto scene = [&](std::span<const renderer::LightDesc> lights) {
        return renderer::FrameDesc{
            .camera = camera, .previousCamera = camera, .instances = instances, .lights = lights};
    };
    // The key light again, as a glowing surface that comes and goes: no light of the scene changes.
    const renderer::MaterialId glowing = f.addMaterial({.emissive = {800.0F, 800.0F, 800.0F}});
    const renderer::Placement lamp = placeAt({-1.0, 2.0, -1.6}, {0.5F, 0.5F, 1.0F},
                                             quatFromAxisAngle({1.0F, 0.0F, 0.0F}, 0.5F * kPi));
    std::vector withLamp(instances.begin(), instances.end());
    withLamp.push_back({.mesh = quad, .material = glowing, .current = lamp, .previous = lamp});
    renderer::FrameDesc lampOn = scene(off);
    lampOn.instances = withLamp;
    const renderer::FrameTarget target{.extent = kGateExtent};
    const renderer::FrameReadback refOn =
        renderConverge(*f.device, *f.renderer, scene(on), target, kGateReferenceFrames);
    const renderer::FrameReadback refOff =
        renderConverge(*f.device, *f.renderer, scene(off), target, kGateReferenceFrames);
    const renderer::FrameReadback refMoved =
        renderConverge(*f.device, *f.renderer, scene(moved), target, kGateReferenceFrames);
    const renderer::FrameReadback refLamp =
        renderConverge(*f.device, *f.renderer, lampOn, target, kGateReferenceFrames);

    struct Case {
        std::string name;
        renderer::FrameDesc before;
        renderer::FrameDesc after;
        const renderer::FrameReadback* refBefore = nullptr;
        const renderer::FrameReadback* refAfter = nullptr;
    };
    // docs/rendering.md §6.3: a light switched or moved once also restarts the denoiser (M4b), so
    // the LLD's 10 % holds. A glowing surface restarts it where it lit the scene.
    const std::array cases{Case{"off", scene(on), scene(off), &refOn, &refOff},
                           Case{"on", scene(off), scene(on), &refOff, &refOn},
                           Case{"moved", scene(on), scene(moved), &refOn, &refMoved},
                           Case{"surface off", lampOn, scene(off), &refLamp, &refOff},
                           Case{"surface on", scene(off), lampOn, &refOff, &refLamp}};
    const auto checkResponse = [&](const Case& c, const std::string& suffix) {
        const AntilagResult r = runAntilag(f, c.before, c.after, *c.refBefore, *c.refAfter);
        MESSAGE("D-b light " << c.name << suffix << ": region error at frames 1/3/8 " << r.error1
                             << "/" << r.error3 << "/" << r.error8
                             << " of the step, FLIP at frames 3/30 " << r.flip3 << "/" << r.flip30);
        CHECK(r.nonFinite == 0);
        // A new glowing surface must light the room promptly without excessive grain.
        if (c.refAfter == &refLamp) {
            CHECK(r.error3 <= 0.05);
            CHECK(r.flip3 <= 0.08F);
        }
        CHECK(r.error8 <= 0.10);
        CHECK(r.flip30 <= 0.10F);
    };
    // M5: the same bounds hold through TAAU at the High nominal scale.
    const std::array<renderer::Upscaling, 2> upscalings{renderer::NoUpscale{},
                                                        renderer::Taau{.renderScale = 0.75F}};
    for (const renderer::Upscaling& upscaling : upscalings) {
        for (Case c : cases) {
            c.before.upscaling = upscaling;
            c.after.upscaling = upscaling;
            checkResponse(c, upscaling.index() == 0 ? "" : " (TAAU 0.75)");
        }
    }
    // The sparse GI rates (§5.2.1) at native resolution: fewer GI samples must not add lag.
    for (const GiRateCase& rate : kGiRates) {
        if (rate.rate == renderer::GiRate::Full) {
            continue;
        }
        const std::string rateName(rate.name);
        for (Case c : cases) {
            c.before.giRate = rate.rate;
            c.after.giRate = rate.rate;
            checkResponse(c, " (" + rateName + ")");
        }
    }
}

TEST_CASE("D-b: lighting follows emitters that keep moving") {
    RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MeshId sphere = f.addMesh(makeSphere(12, 24));
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::MaterialId glow = f.addMaterial(
        {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = {800.0F, 800.0F, 800.0F}});
    const Quat flat = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi);
    renderer::CameraDesc camera = cameraAt({0.0, 1.4, 1.5});
    camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.3F);

    // The emitter crosses the room at 1.5 m/s and 60 Hz, turning, above a box that casts a shadow.
    enum class Emitter : std::uint8_t { Light, Lamp, Swarm };
    constexpr std::uint32_t kFrames = 64;
    constexpr std::uint32_t kLagFrames = 16;
    // 12 x 12 equal lamps: enough for the reservoirs to be reused over time (§4.2).
    constexpr int kSwarmSide = 12;
    std::vector<renderer::InstanceDesc> instances;
    std::array<renderer::LightDesc, 1> light{};
    const auto sceneAt = [&](Emitter emitter, std::uint32_t frame) {
        instances.clear();
        const auto add = [&](renderer::MeshId mesh, renderer::MaterialId material,
                             const renderer::Placement& now, const renderer::Placement& before) {
            instances.push_back(
                {.mesh = mesh, .material = material, .current = now, .previous = before});
        };
        const auto still = [&](renderer::MeshId mesh, const renderer::Placement& p) {
            add(mesh, gray, p, p);
        };
        still(quad, placeAt({0.0, 0.0, -1.5}, {6.0F, 5.0F, 1.0F}, flat));
        still(quad, placeAt({0.0, 1.5, -3.5}, {6.0F, 3.0F, 1.0F}));
        still(sphere, placeAt({0.0, 0.5, -2.0}, {0.4F, 0.4F, 0.4F}));
        const auto x = [](std::uint32_t i) { return -0.8 + (0.025 * i); };
        const auto turn = [](std::uint32_t i) {
            return quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.05F * static_cast<float>(i));
        };
        const std::uint32_t previous = frame == 0 ? 0 : frame - 1;
        light[0] = {.type = renderer::LightType::Spot,
                    .placement = placeAt({x(frame), 1.8, -1.6}),
                    .intensity = emitter == Emitter::Light ? 80.0F : 0.0F,
                    .radius = 0.05F};
        const auto lamp = [&](Vec3d offset, float radius) {
            const auto place = [&](std::uint32_t i) {
                return placeAt({x(i) + offset.x, 1.8 + offset.y, -1.6 + offset.z},
                               {radius, radius, radius}, turn(i));
            };
            add(sphere, glow, place(frame), place(previous));
        };
        if (emitter == Emitter::Lamp) {
            lamp({}, 0.15F);
        } else if (emitter == Emitter::Swarm) {
            for (int row = 0; row < kSwarmSide; ++row) {
                for (int column = 0; column < kSwarmSide; ++column) {
                    lamp({0.04 * (column - 5.5), 0.0, 0.04 * (row - 5.5)}, 0.0125F);
                }
            }
        }
        return renderer::FrameDesc{
            .camera = camera, .previousCamera = camera, .instances = instances, .lights = light};
    };

    struct Case {
        std::string name;
        Emitter emitter;
    };
    for (const Case& c : {Case{"light", Emitter::Light}, Case{"lamp", Emitter::Lamp},
                          Case{"swarm", Emitter::Swarm}}) {
        const renderer::FrameTarget target{.extent = kGateExtent};
        const auto reference = [&](std::uint32_t frame) {
            return radianceLuminance(renderConverge(*f.device, *f.renderer,
                                                    sceneAt(c.emitter, frame), target,
                                                    kGateReferenceFrames / 4));
        };
        const std::vector<double> before = reference(kFrames - 1 - kLagFrames);
        const std::vector<double> now = reference(kFrames - 1);
        std::vector<double> temporal;
        runTemporal(
            *f.device, *f.renderer, target, kFrames,
            [&](std::uint32_t i) { return sceneAt(c.emitter, i); },
            [](std::uint32_t i) {
                return i + 1 == kFrames ? renderer::Readback::Radiance : renderer::Readback::None;
            },
            [&](std::uint32_t, const renderer::FrameReadback& r) {
                CHECK(nonFinite(r) == 0);
                temporal = radianceLuminance(r);
            });
        const double grain = grainOf(temporal, now);
        // How much of the image kLagFrames earlier remains: the error projected on the change,
        // both relative to the brighter image, where the change exceeds 10 %.
        double along = 0.0;
        double change = 0.0;
        for (std::size_t i = 0; i < now.size(); ++i) {
            const double scale = 1.0 / std::max({now[i], before[i], 1e-6});
            const double d = (before[i] - now[i]) * scale;
            if (std::abs(d) > 0.1) {
                along += (temporal[i] - now[i]) * scale * d;
                change += d * d;
            }
        }
        REQUIRE(change > 0.0);
        const double lag = along / change;
        MESSAGE("D-b moving " << c.name << ": " << lag
                              << " of the lighting 16 frames earlier, grain " << grain);
        // Measured 0.13, 0.11 and 0.12; 1.41, 0.82 and 0.67 before the renderer tracked emitters.
        CHECK(std::abs(lag) <= 0.25);
    }
}

TEST_CASE("D-b: a turning sun leaves what it does not reach as quiet as a still one") {
    RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::MeshId sphere = f.addMesh(makeSphere(12, 24));
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::MaterialId glow = f.addMaterial(
        {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = {800.0F, 800.0F, 800.0F}});
    const Quat flat = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi);
    // Only a lamp lights the floor and the wall: a roof hides them from the sun wherever it turns
    // to.
    const auto still = [](renderer::MeshId mesh, renderer::MaterialId material,
                          const renderer::Placement& p) {
        return renderer::InstanceDesc{
            .mesh = mesh, .material = material, .current = p, .previous = p};
    };
    const std::array instances{
        still(quad, gray, placeAt({0.0, 0.0, -1.5}, {6.0F, 5.0F, 1.0F}, flat)),
        still(quad, gray, placeAt({0.0, 1.5, -3.5}, {6.0F, 3.0F, 1.0F})),
        still(box, gray, placeAt({0.0, 4.0, -1.5}, {16.0F, 0.2F, 16.0F})),
        still(sphere, gray, placeAt({0.0, 0.5, -2.0}, {0.4F, 0.4F, 0.4F})),
        still(sphere, glow, placeAt({-0.8, 1.8, -1.6}, {0.15F, 0.15F, 0.15F}))};
    renderer::CameraDesc camera = cameraAt({0.0, 1.4, 1.5});
    camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.3F);

    constexpr std::uint32_t kFrames = 64;
    constexpr std::uint32_t kSettled = 32;
    // RMS change of a pixel from one frame to the next once the histories are full, relative to it.
    const auto flicker = [&](float degreesPerFrame) {
        std::array<renderer::LightDesc, 1> sun{};
        std::vector<double> last;
        double sum = 0.0;
        std::size_t count = 0;
        runTemporal(
            *f.device, *f.renderer, {.extent = kGateExtent}, kFrames,
            [&](std::uint32_t i) {
                const float angle = degreesPerFrame * (static_cast<float>(i) - (0.5F * kFrames));
                sun[0] = {.type = renderer::LightType::Directional,
                          .placement = placeAt({}, {1.0F, 1.0F, 1.0F},
                                               quatFromAxisAngle({1.0F, 0.0F, 0.0F},
                                                                 (angle - 90.0F) * kPi / 180.0F)),
                          .intensity = 1000.0F,
                          .angularRadius = 0.00465F};
                return renderer::FrameDesc{.camera = camera,
                                           .previousCamera = camera,
                                           .instances = instances,
                                           .lights = sun};
            },
            [](std::uint32_t i) {
                return i >= kSettled ? renderer::Readback::Radiance : renderer::Readback::None;
            },
            [&](std::uint32_t, const renderer::FrameReadback& r) {
                CHECK(nonFinite(r) == 0);
                std::vector<double> now = radianceLuminance(r);
                for (std::size_t i = 0; i < last.size(); ++i) {
                    const double d = (now[i] - last[i]) / std::max({now[i], last[i], 1e-6});
                    sum += d * d;
                    ++count;
                }
                last = std::move(now);
            });
        return std::sqrt(sum / static_cast<double>(count));
    };
    const double quiet = flicker(0.0F);
    const double turning = flicker(1.25F);
    MESSAGE("D-b shade under a turning sun: change per frame " << turning << ", under a still one "
                                                               << quiet);
    REQUIRE(quiet > 0.0);
    CHECK(turning <= 1.25 * quiet);
}

TEST_CASE("T: the upscalers against the native reference, static and in a dolly") {
    // docs/rendering.md §7.3: the D-a view at each render scale, static at frame 32 and per
    // sampled frame of a 60-frame dolly, against native Converge references.
    RendererFixture f;
    const DetailScene scene = makeDetailScene(f);
    const renderer::FrameTarget target{.extent = kGateExtent};
    constexpr std::uint32_t kStatic = 32;
    constexpr std::uint32_t kDollyFrames = 60;
    constexpr std::uint32_t kDollyReferenceFrames = 1024;
    constexpr std::array<std::uint32_t, 6> kDollySamples{9, 19, 29, 39, 49, 59};
    constexpr double kDollyStep = 0.01; // Meters per frame toward -Z.
    const auto dollyAt = [&](std::uint32_t i) {
        renderer::CameraDesc c = scene.camera;
        c.position.z -= kDollyStep * i;
        return c;
    };
    const auto flipOf = [](const renderer::FrameReadback& reference,
                           const renderer::FrameReadback& test) {
        return meanFlip(displayBytes(reference), displayBytes(test), kGateExtent.width,
                        kGateExtent.height);
    };
    const renderer::FrameReadback still =
        renderConverge(*f.device, *f.renderer, scene.frame(scene.camera, scene.camera), target,
                       kGateReferenceFrames);
    std::vector<renderer::FrameReadback> dolly;
    dolly.reserve(kDollySamples.size());
    for (const std::uint32_t i : kDollySamples) {
        dolly.push_back(renderConverge(*f.device, *f.renderer, scene.frame(dollyAt(i), dollyAt(i)),
                                       target, kDollyReferenceFrames));
    }

    // Calibrated (docs/rendering.md §7.3): measured 0.039, 0.045, 0.047 and 0.060. The LLD's 0.03
    // and 0.04 at scales 1.0 and 0.75 sit below the denoiser's own residual (D-a: 0.051 without
    // TAAU), so those bounds are the measurements plus margin.
    using enum renderer::Upscaler;
    struct Case {
        std::string name;
        renderer::Taau upscaling;
        double bound;
    };
    std::vector<Case> cases;
    for (const auto& [name, upscaler] :
         {std::pair{"TAAU", Taau}, std::pair{"FSR 3.1", Fsr3}, std::pair{"DLSS", Dlss},
          std::pair{"DLSS-RR", DlssRr}, std::pair{"FSR 4", Fsr4}, std::pair{"XeSS", Xess}}) {
        if (!f.renderer->upscalerAvailable(upscaler)) {
            continue;
        }
        for (const auto& [scale, bound] : {std::pair{1.0F, 0.045}, std::pair{0.75F, 0.05},
                                           std::pair{0.67F, 0.055}, std::pair{0.5F, 0.07}}) {
            // Ray reconstruction measured 0.020, 0.024, 0.027 and 0.032, and 0.042 in the dolly.
            cases.push_back({name, renderer::Taau{.renderScale = scale, .upscaler = upscaler},
                             upscaler == DlssRr ? 0.035 : bound});
        }
    }
    for (const Case& c : cases) {
        double staticFlip = 0.0;
        runTemporal(
            *f.device, *f.renderer, target, kStatic + 1,
            [&](std::uint32_t) {
                renderer::FrameDesc frame = scene.frame(scene.camera, scene.camera);
                frame.upscaling = c.upscaling;
                return frame;
            },
            [&](std::uint32_t i) {
                return i == kStatic ? renderer::Readback::Radiance | renderer::Readback::Display
                                    : renderer::Readback::None;
            },
            [&](std::uint32_t, const renderer::FrameReadback& r) {
                CHECK(nonFinite(r) == 0);
                staticFlip = flipOf(still, r);
            });
        double worstDolly = 0.0; // The p95 of 6 samples is their maximum.
        runTemporal(
            *f.device, *f.renderer, target, kDollyFrames,
            [&](std::uint32_t i) {
                renderer::FrameDesc frame = scene.frame(dollyAt(i), dollyAt(i == 0 ? 0 : i - 1));
                frame.upscaling = c.upscaling;
                return frame;
            },
            [&](std::uint32_t i) {
                return std::ranges::contains(kDollySamples, i) ? renderer::Readback::Display
                                                               : renderer::Readback::None;
            },
            [&](std::uint32_t i, const renderer::FrameReadback& r) {
                // Not find() - begin(): MSVC 19.51 takes them from two copies of a captured
                // constexpr array.
                const auto k = static_cast<std::size_t>(std::ranges::count_if(
                    kDollySamples, [i](std::uint32_t sample) { return sample < i; }));
                worstDolly = std::max(worstDolly, flipOf(dolly[k], r));
            });
        MESSAGE("T " << c.name << " scale " << c.upscaling.renderScale << ": static FLIP "
                     << staticFlip << ", dolly p95 FLIP " << worstDolly);
        CHECK(staticFlip <= c.bound);
        CHECK(worstDolly <= c.bound + (c.upscaling.upscaler == DlssRr ? 0.012 : 0.03));
    }
}

} // namespace kagami::test

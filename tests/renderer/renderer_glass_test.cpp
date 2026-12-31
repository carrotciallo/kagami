// SPDX-License-Identifier: Apache-2.0
// M6 glass view gates (docs/rendering.md §9.2, §9.4): a sunlit floor with smooth, rough and
// stacked glass, real time against the reference per object.

#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <variant>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::Readback;

constexpr platform::Extent kGlassExtent{.width = 480, .height = 270};
constexpr std::uint32_t kGlassReferenceFrames = 1024;
constexpr std::size_t kObjects = 5;
/// Per instance index, which the visibility readback holds.
constexpr std::array<std::string_view, kObjects> kObjectNames{
    "floor", "smooth sphere", "frosted sphere before the box", "rough sphere", "rough box"};

/// A grey floor under a sun behind the objects, three glass spheres (roughness 0, 0.25, 0.5) and
/// a rough glass box (0.3) behind the middle one, all absorbing slightly.
struct GlassView {
    RendererFixture f;
    std::vector<renderer::InstanceDesc> instances;
    std::array<renderer::LightDesc, 1> lights{renderer::LightDesc{
        .type = renderer::LightType::Directional,
        .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.9F)),
        .intensity = 6.0F,
        .angularRadius = 0.004654F}};
    std::uint32_t lightingDivisor = 1; ///< Of the frames; more than 1 with GiRate::Quarter.

    explicit GlassView(float transmission = 1.0F) {
        const renderer::MeshId quad = f.addMesh(makeQuad());
        const renderer::MeshId sphere = f.addMesh(makeSphere(48, 96));
        const renderer::MeshId box = f.addMesh(makeBox());
        const auto glass = [&](float roughness) {
            return f.addMaterial({.metallic = 0.0F,
                                  .roughness = roughness,
                                  .transmission = transmission,
                                  .thickness = 1.0F,
                                  .attenuationDistance = 1.0F,
                                  .attenuationColor = {0.6F, 0.85F, 0.95F}});
        };
        const renderer::Placement floor =
            placeAt({0.0, -0.5, -3.0}, {20.0F, 20.0F, 1.0F},
                    quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi));
        instances.push_back({.mesh = quad,
                             .material = f.addMaterial({.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F},
                                                        .metallic = 0.0F,
                                                        .roughness = 0.8F}),
                             .current = floor,
                             .previous = floor});
        const std::array xs{-1.2, 0.0, 1.2};
        const std::array roughness{0.0F, 0.25F, 0.5F};
        for (std::size_t i = 0; i < xs.size(); ++i) {
            const renderer::Placement p = placeAt({xs.at(i), 0.0, -3.0}, {0.5F, 0.5F, 0.5F});
            instances.push_back(
                {.mesh = sphere, .material = glass(roughness.at(i)), .current = p, .previous = p});
        }
        const renderer::Placement b = placeAt({0.0, 0.3, -4.5}, {3.5F, 1.6F, 0.6F});
        instances.push_back({.mesh = box, .material = glass(0.3F), .current = b, .previous = b});
    }

    [[nodiscard]] renderer::FrameDesc frame(const renderer::CameraDesc& camera,
                                            const renderer::CameraDesc& previous,
                                            Accumulation mode) const {
        return {.camera = camera,
                .previousCamera = previous,
                .instances = instances,
                .lights = lights,
                .environment = {.radiance = {0.15F, 0.17F, 0.2F}},
                .accumulation = mode,
                .upscaling = mode == Accumulation::Temporal
                                 ? renderer::Upscaling{renderer::Taau{.renderScale = 1.0F}}
                                 : renderer::Upscaling{},
                .giRate = lightingDivisor > 1 ? renderer::GiRate::Quarter : renderer::GiRate::Full,
                .lightingDivisor = lightingDivisor};
    }

    [[nodiscard]] renderer::FrameReadback reference(const renderer::CameraDesc& camera) const {
        return f.render(
            frame(camera, camera, Accumulation::Converge),
            {.extent = kGlassExtent, .readbacks = Readback::Radiance | Readback::Visibility},
            kGlassReferenceFrames);
    }
};

[[nodiscard]] double luminance(const std::vector<float>& radiance, std::size_t pixel) {
    return (0.2627 * radiance[4 * pixel]) + (0.678 * radiance[(4 * pixel) + 1]) +
           (0.0593 * radiance[(4 * pixel) + 2]);
}

struct ObjectStats {
    /// Mean real-time over mean reference luminance, both capped at 4x the object's reference
    /// median. The cap keeps the sun imaged sub-pixel by smooth glass, which TAAU's 1 / (1 + Y)
    /// weight suppresses by design, from deciding the smooth sphere's mean.
    double ratio;
    double noise; ///< Mean per-pixel temporal standard deviation over the reference mean.
};

/// Per object of `reference`'s visibility: real-time luminance sums `sum` and `sum2` over
/// `frames` frames against the reference.
[[nodiscard]] std::array<ObjectStats, kObjects> perObject(const renderer::FrameReadback& reference,
                                                          const std::vector<double>& sum,
                                                          const std::vector<double>& sum2,
                                                          std::uint32_t frames) {
    std::array<std::vector<double>, kObjects> luminances;
    for (std::size_t p = 0; p < sum.size(); ++p) {
        const std::uint32_t id = reference.visibility[2 * p];
        if (id < kObjects) {
            luminances.at(id).push_back(luminance(reference.radiance, p));
        }
    }
    std::array<double, kObjects> cap{};
    for (std::size_t i = 0; i < kObjects; ++i) {
        std::vector<double>& l = luminances.at(i);
        REQUIRE(!l.empty());
        std::ranges::nth_element(l, l.begin() + static_cast<std::ptrdiff_t>(l.size() / 2));
        cap.at(i) = 4.0 * l[l.size() / 2];
    }
    std::array<double, kObjects> referenceSum{};
    std::array<double, kObjects> realtimeSum{};
    std::array<double, kObjects> uncappedSum{};
    std::array<double, kObjects> deviation{};
    for (std::size_t p = 0; p < sum.size(); ++p) {
        const std::uint32_t id = reference.visibility[2 * p];
        if (id >= kObjects) {
            continue;
        }
        const double mean = sum[p] / frames;
        const double l = luminance(reference.radiance, p);
        referenceSum.at(id) += std::min(l, cap.at(id));
        realtimeSum.at(id) += std::min(mean, cap.at(id));
        uncappedSum.at(id) += l;
        deviation.at(id) += std::sqrt(std::max(0.0, (sum2[p] / frames) - (mean * mean)));
    }
    std::array<ObjectStats, kObjects> stats{};
    for (std::size_t i = 0; i < kObjects; ++i) {
        stats.at(i) = {.ratio = realtimeSum.at(i) / referenceSum.at(i),
                       .noise = deviation.at(i) / uncappedSum.at(i)};
    }
    return stats;
}

/// Pixels of instance `id` in `reference` at least kInset pixels from its silhouette.
[[nodiscard]] std::vector<std::size_t> interior(const renderer::FrameReadback& reference,
                                                std::uint32_t id) {
    constexpr std::size_t kInset = 4;
    const std::size_t w = kGlassExtent.width;
    const std::size_t h = kGlassExtent.height;
    const auto inside = [&](std::size_t x, std::size_t y) {
        for (std::size_t v = y - kInset; v <= y + kInset; ++v) {
            for (std::size_t u = x - kInset; u <= x + kInset; ++u) {
                if (reference.visibility[2 * ((v * w) + u)] != id) {
                    return false;
                }
            }
        }
        return true;
    };
    std::vector<std::size_t> pixels;
    for (std::size_t y = kInset; y + kInset < h; ++y) {
        for (std::size_t x = kInset; x + kInset < w; ++x) {
            if (inside(x, y)) {
                pixels.push_back((y * w) + x);
            }
        }
    }
    return pixels;
}

/// `l` at pixel `p` (at least 2 pixels inside the image), capped at `cap` and blurred by a 5x5
/// binomial kernel.
[[nodiscard]] double blurred(const std::vector<double>& l, double cap, std::size_t p) {
    constexpr std::array<double, 5> kBinomial{1.0, 4.0, 6.0, 4.0, 1.0};
    const std::size_t w = kGlassExtent.width;
    double sum = 0.0;
    for (std::size_t j = 0; j < kBinomial.size(); ++j) {
        for (std::size_t i = 0; i < kBinomial.size(); ++i) {
            sum +=
                kBinomial.at(i) * kBinomial.at(j) * std::min(l[p + (j * w) + i - (2 * w) - 2], cap);
        }
    }
    return sum / 256.0;
}

/// Mean absolute error against `reference` inside instance `id` (interior()), both blurred and
/// capped at 4x the region's reference median so noise and the sub-pixel sun do not decide it,
/// over the reference mean: an image that lags or blurs behind a moving camera adds to it.
[[nodiscard]] double blurredError(const renderer::FrameReadback& reference, std::uint32_t id,
                                  const std::vector<double>& image) {
    const std::vector<std::size_t> pixels = interior(reference, id);
    REQUIRE(pixels.size() >= 100);
    std::vector<double> truth(image.size());
    for (std::size_t p = 0; p < truth.size(); ++p) {
        truth[p] = luminance(reference.radiance, p);
    }
    std::vector<double> region(pixels.size());
    std::ranges::transform(pixels, region.begin(), [&](std::size_t p) { return truth[p]; });
    std::ranges::nth_element(region,
                             region.begin() + static_cast<std::ptrdiff_t>(region.size() / 2));
    const double cap = 4.0 * region[region.size() / 2];
    double error = 0.0;
    double total = 0.0;
    for (const std::size_t p : pixels) {
        const double t = blurred(truth, cap, p);
        error += std::abs(blurred(image, cap, p) - t);
        total += t;
    }
    return error / total;
}

/// Per-pixel luminance sums over the frames a real-time run reads back.
struct Run {
    std::vector<double> sum;
    std::vector<double> sum2;
};

/// Renders `frames` real-time frames of `view`, the camera at `camera(i)` in frame i, and returns
/// the luminance sums of the last `tail`.
template <typename CameraAt>
[[nodiscard]] Run runRealtime(const GlassView& view, CameraAt camera, std::uint32_t frames,
                              std::uint32_t tail,
                              renderer::Upscaling upscaling = renderer::Taau{.renderScale = 1.0F}) {
    const std::size_t pixels = std::size_t{kGlassExtent.width} * kGlassExtent.height;
    Run run{.sum = std::vector<double>(pixels, 0.0), .sum2 = std::vector<double>(pixels, 0.0)};
    for (std::uint32_t i = 0; i < frames; ++i) {
        unwrap(view.f.device->beginFrame(), "beginFrame");
        renderer::FrameDesc frame =
            view.frame(camera(i), camera(i == 0 ? 0 : i - 1), Accumulation::Temporal);
        frame.upscaling = upscaling;
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        const bool last = i >= frames - tail;
        unwrap(view.f.renderer->renderFrame(
                   frame, {.extent = kGlassExtent,
                           .readbacks = last ? Readback::Radiance : Readback::None}),
               "renderFrame");
        if (!last) {
            continue;
        }
        const renderer::FrameReadback r = value(view.f.renderer->readback(), "readback");
        for (std::size_t p = 0; p < pixels; ++p) {
            const double l = luminance(r.radiance, p);
            run.sum[p] += l;
            run.sum2[p] += l * l;
        }
    }
    return run;
}

[[nodiscard]] renderer::CameraDesc glassCamera() {
    return cameraAt({0.0, 0.3, 0.0}, 0.9F);
}

[[nodiscard]] double resetBrightness(RendererFixture& f, const renderer::FrameDesc& base,
                                     std::uint32_t target, renderer::Accumulation mode,
                                     renderer::Upscaling upscaling, double cap,
                                     platform::Extent extent) {
    renderer::FrameReadback r;
    for (std::uint32_t i = 0; i <= target; ++i) {
        unwrap(f.device->beginFrame(), "beginFrame");
        renderer::FrameDesc frame = base;
        frame.accumulation = mode;
        frame.upscaling = upscaling;
        frame.frameIndex = i;
        frame.resetHistory = i == 0;
        unwrap(f.renderer->renderFrame(
                   frame, {.extent = extent,
                           .readbacks = i == target ? Readback::Radiance : Readback::None}),
               "renderFrame");
        if (i == target) {
            r = value(f.renderer->readback(), "readback");
        }
    }
    const std::size_t pixels = r.radiance.size() / 4;
    double sum = 0.0;
    for (std::size_t p = 0; p < pixels; ++p) {
        sum += std::min(luminance(r.radiance, p), cap);
    }
    return sum;
}

} // namespace

TEST_CASE("M6 glass view: real time matches the reference per object, steadily") {
    // §9.2: without the translucent denoiser the rough spheres read 0.80 at 5-6 % temporal noise;
    // with it, before path regularization and the firefly clamp, 0.93-0.95 at up to 3.8 %.
    constexpr std::uint32_t kFrames = 64;
    constexpr std::uint32_t kTail = 16;
    const GlassView view;
    const renderer::FrameReadback reference = view.reference(glassCamera());
    const Run run = runRealtime(view, [](std::uint32_t) { return glassCamera(); }, kFrames, kTail);
    const auto stats = perObject(reference, run.sum, run.sum2, kTail);
    for (std::size_t i = 0; i < kObjects; ++i) {
        CAPTURE(kObjectNames.at(i));
        MESSAGE("mean ratio " << stats.at(i).ratio << ", temporal noise " << stats.at(i).noise);
        CHECK(stats.at(i).ratio >= 0.90);
        CHECK(stats.at(i).ratio <= 1.05);
        CHECK(stats.at(i).noise <= 0.02);
    }
}

TEST_CASE("Lighting grid: one lit pixel in sixteen keeps the mean of every object") {
    // docs/rendering.md §6.4, for the frosted view and its opaque twin.
    constexpr std::uint32_t kFrames = 96;
    constexpr std::uint32_t kTail = 32;
    for (const float transmission : {0.0F, 1.0F}) {
        GlassView view(transmission);
        const renderer::FrameReadback reference = view.reference(glassCamera());
        view.lightingDivisor = 4;
        const Run run =
            runRealtime(view, [](std::uint32_t) { return glassCamera(); }, kFrames, kTail);
        const auto stats = perObject(reference, run.sum, run.sum2, kTail);
        for (std::size_t i = 0; i < kObjects; ++i) {
            CAPTURE(transmission);
            CAPTURE(kObjectNames.at(i));
            MESSAGE("mean ratio " << stats.at(i).ratio << ", temporal noise " << stats.at(i).noise);
            CHECK(stats.at(i).ratio >= 0.88);
            CHECK(stats.at(i).ratio <= 1.08);
            CHECK(stats.at(i).noise <= 0.05);
        }
    }
}

TEST_CASE("M6 glass view: indirect light reaches the floor in glass shadows") {
    // The opaque direct-only reference isolates the umbra independently of the glass estimate.
    const auto camera = glassCamera();
    const auto mask = [&] {
        const GlassView opaque(0.0F);
        auto frame = opaque.frame(camera, camera, Accumulation::Converge);
        frame.indirectLighting = false;
        return opaque.f.render(
            frame, {.extent = kGlassExtent, .readbacks = Readback::Radiance | Readback::Visibility},
            kGlassReferenceFrames);
    }();
    const GlassView view;
    const auto reference = view.reference(camera);
    // The last 16 of 64 frames, without upscaling and through TAAU at scale 1.
    constexpr std::uint32_t kTail = 16;
    std::vector<std::size_t> pixels;
    std::vector<double> region;
    for (std::size_t p = 0; p < reference.radiance.size() / 4; ++p) {
        if (mask.visibility[2 * p] == 0 && luminance(mask.radiance, p) < 0.01) {
            pixels.push_back(p);
            region.push_back(luminance(reference.radiance, p));
        }
    }
    REQUIRE(pixels.size() >= 2000);
    const auto middle = region.begin() + static_cast<std::ptrdiff_t>(region.size() / 2);
    std::ranges::nth_element(region, middle);
    const double cap = 4.0 * *middle;
    for (const renderer::Upscaling upscaling :
         {renderer::Upscaling{renderer::NoUpscale{}},
          renderer::Upscaling{renderer::Taau{.renderScale = 1.0F}}}) {
        const Run run =
            runRealtime(view, [&](std::uint32_t) { return camera; }, 64, kTail, upscaling);
        double truth = 0.0;
        double realtime = 0.0;
        for (const std::size_t p : pixels) {
            truth += std::min(luminance(reference.radiance, p), cap);
            realtime += std::min(run.sum[p] / kTail, cap);
        }
        // TAAU read 1.33 while dn_temporal followed the jitter (§7.1).
        const bool taau = std::holds_alternative<renderer::Taau>(upscaling);
        const std::string_view label = taau ? "TAAU" : "NoUpscale";
        MESSAGE(label << " glass shadow mean ratio " << realtime / truth);
        CHECK(realtime / truth >= 0.93);
        // Measured 1.003 and 1.072 (1.063 before dn_temporal passed on raw samples at the edge).
        // TAAU's reconstruction kernel reaches across the shadow edge: four fifths of its excess
        // lie on the outermost ring of umbra pixels.
        CHECK(realtime / truth <= (taau ? 1.08 : 1.02));
    }
}

TEST_CASE("M6 opaque control: jittered shadows and sparse GI preserve surface means") {
    constexpr std::uint32_t kFrames = 64;
    constexpr std::uint32_t kTail = 16;
    const GlassView view(0.0F);
    const renderer::FrameReadback reference = view.reference(glassCamera());
    const Run run = runRealtime(view, [](std::uint32_t) { return glassCamera(); }, kFrames, kTail);
    const auto stats = perObject(reference, run.sum, run.sum2, kTail);
    // DI temporal visibility raised the floor to 0.959. One bounce on a cache miss (§5.1)
    // also lifts the spheres from 0.943-0.949 and the box from 0.905 (#58). Sharper TAAU (§7.1:
    // dn_temporal on the unjittered grid) stopped the lit floor bleeding into the objects: the
    // rough sphere went from 0.964 to 0.958. Keeping the spatial GI result out of the temporal
    // history (§5.2, crease fireflies) took the frosted sphere from 0.970 to 0.960 and the floor
    // from 0.968 to 0.962 at 64 frames.
    constexpr std::array<double, kObjects> kMinimum{0.96, 0.955, 0.955, 0.955, 0.95};
    for (std::size_t i = 0; i < kObjects; ++i) {
        CAPTURE(kObjectNames.at(i));
        MESSAGE("opaque mean ratio " << stats.at(i).ratio);
        CHECK(stats.at(i).ratio >= kMinimum.at(i));
        CHECK(stats.at(i).ratio <= 1.05);
    }
}

TEST_CASE("M6 glass view: a moving camera keeps the per-object means") {
    // §9.2: the translucent history reprojects with the refracting surface's motion, or behind
    // smooth glass with its refraction anchor's; ignoring motion moved the stacked and rough
    // spheres by -14 % and +7.5 %.
    constexpr std::uint32_t kFrames = 48;
    const GlassView view;
    const auto camera = [](std::uint32_t i) {
        const double t = static_cast<double>(i) / (kFrames - 1);
        return cameraAt({-0.4 + (0.8 * t), 0.3, 0.0}, 0.9F);
    };
    const renderer::FrameReadback reference = view.reference(camera(kFrames - 1));
    const Run moving = runRealtime(view, camera, kFrames, 1);
    const auto stats = perObject(reference, moving.sum, moving.sum2, 1);
    const Run still =
        runRealtime(view, [&](std::uint32_t) { return camera(kFrames - 1); }, kFrames, 1);
    const auto stillStats = perObject(reference, still.sum, still.sum2, 1);
    for (std::size_t i = 0; i < kObjects; ++i) {
        CAPTURE(kObjectNames.at(i));
        MESSAGE("moving ratio " << stats.at(i).ratio << ", static " << stillStats.at(i).ratio);
        CHECK(std::abs(stats.at(i).ratio - stillStats.at(i).ratio) <= 0.06);
    }
    // §9.2 refraction anchors: the images smooth glass shows follow what they show, not the glass.
    const double stillError = blurredError(reference, 1, still.sum);
    const double movingError = blurredError(reference, 1, moving.sum);
    MESSAGE("smooth sphere error against the reference: static " << stillError << ", moving "
                                                                 << movingError);
    // Surface motion gave 0.0277; anchor motion alone 0.0140, with tap rejection 0.0047.
    CHECK(movingError - stillError <= 0.02);
}

TEST_CASE("M6 glass view reference: fireflies stay rare and do not grow with samples") {
    // §9.5 across a sunlit view: light through glass is NEE's, so fireflies converge away.
    const GlassView view;
    const auto fireflies = [&](std::uint32_t frames) {
        return countFireflies(
            view.f.render(view.frame(glassCamera(), glassCamera(), Accumulation::Converge),
                          {.extent = kGlassExtent, .readbacks = Readback::Radiance}, frames),
            kGlassExtent);
    };
    const std::uint32_t few = fireflies(256);
    const std::uint32_t many = fireflies(1024);
    MESSAGE("glass view fireflies at 256 spp " << few << ", at 1024 spp " << many);
    CHECK(many <= few);
    CHECK(std::size_t{many} * 10000 <= std::size_t{kGlassExtent.width} * kGlassExtent.height);
}

TEST_CASE("M6 opaque room: brightness after a history reset settles on the reference") {
    RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId wall = f.addMaterial(
        {.baseColorFactor = {0.8F, 0.78F, 0.74F, 1.0F}, .metallic = 0.0F, .roughness = 0.9F});
    const Vec3 x{1.0F, 0.0F, 0.0F};
    const Vec3 y{0.0F, 1.0F, 0.0F};
    const std::array placements{
        placeAt({0.0F, -1.0F, 0.0F}, {2.02F, 2.02F, 1.0F}, quatFromAxisAngle(x, -0.5F * kPi)),
        placeAt({0.0F, 1.0F, 0.0F}, {2.02F, 2.02F, 1.0F}, quatFromAxisAngle(x, 0.5F * kPi)),
        placeAt({0.0F, 0.0F, -1.0F}, {2.02F, 2.02F, 1.0F}, {}),
        placeAt({-1.0F, 0.0F, 0.0F}, {2.02F, 2.02F, 1.0F}, quatFromAxisAngle(y, 0.5F * kPi)),
        placeAt({1.0F, 0.0F, 0.0F}, {2.02F, 2.02F, 1.0F}, quatFromAxisAngle(y, -0.5F * kPi)),
        placeAt({0.0F, 0.0F, 1.0F}, {2.02F, 2.02F, 1.0F}, quatFromAxisAngle(y, kPi))};
    std::vector<renderer::InstanceDesc> instances;
    instances.reserve(placements.size());
    for (const renderer::Placement& p : placements) {
        instances.push_back({.mesh = quad, .material = wall, .current = p, .previous = p});
    }
    const std::array lights{renderer::LightDesc{
        .type = renderer::LightType::Rect,
        .placement = placeAt({0.0F, 0.99F, 0.0F}, {}, quatFromAxisAngle(x, -0.5F * kPi)),
        .intensity = 200.0F,
        .size = {0.5F, 0.5F}}};
    const renderer::CameraDesc camera = cameraAt({0.0F, 0.0F, 0.55F}, 0.9F);
    const renderer::FrameDesc base{.camera = camera,
                                   .previousCamera = camera,
                                   .instances = instances,
                                   .lights = lights,
                                   .environment = {.radiance = {0.05F, 0.06F, 0.08F}}};
    renderer::FrameDesc refFrame = base;
    refFrame.accumulation = Accumulation::Converge;
    const renderer::FrameReadback reference = f.render(
        refFrame, {.extent = kGlassExtent, .readbacks = Readback::Radiance}, kGlassReferenceFrames);
    const std::size_t pixels = reference.radiance.size() / 4;
    std::vector<double> l(pixels);
    for (std::size_t p = 0; p < pixels; ++p) {
        l[p] = luminance(reference.radiance, p);
    }
    std::vector<double> sorted = l;
    std::ranges::nth_element(sorted,
                             sorted.begin() + static_cast<std::ptrdiff_t>(sorted.size() / 2));
    const double cap = 4.0 * sorted[sorted.size() / 2];
    double truth = 0.0;
    for (const double v : l) {
        truth += std::min(v, cap);
    }
    // The first history-reset frames are the cache warm-up; the late frame is after the cache
    // has filled. Bounds match the existing opaque-control and glass-shadow gates.
    struct Mode {
        std::string_view name;
        renderer::Accumulation accumulation;
        renderer::Upscaling upscaling;
    };
    const std::array modes{
        Mode{"NoUpscale", Accumulation::Temporal, renderer::Upscaling{renderer::NoUpscale{}}},
        Mode{"TAAU", Accumulation::Temporal,
             renderer::Upscaling{renderer::Taau{.renderScale = 1.0F}}},
        Mode{"Mean", Accumulation::Mean, renderer::Upscaling{renderer::NoUpscale{}}}};
    for (const std::uint32_t target : {16U, 256U}) {
        for (const Mode& mode : modes) {
            const double ratio = resetBrightness(f, base, target, mode.accumulation, mode.upscaling,
                                                 cap, kGlassExtent) /
                                 truth;
            MESSAGE("opaque room " << mode.name << " frame " << target << " ratio " << ratio);
            CHECK(ratio >= 0.93);
            CHECK(ratio <= 1.05);
        }
    }
}

} // namespace kagami::test

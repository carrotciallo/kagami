// SPDX-License-Identifier: Apache-2.0
// Gate D-d (docs/rendering.md §6.3): a figure runs over a sunlit floor below the physical sky, at a
// frame rate above the simulation's. The Temporal path at 480x270, scale 1.0, against Converge of
// the same instants. Three cases upscale from scale 0.65 and measure the edges of the shadows:
// moving ones, still ones under a moving camera, and still ones beside something that moves.
// Another looks at still lines thinner than a pixel.

#include "renderer_fixtures.hpp"
#include "temporal_gate.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <numeric>
#include <utility>
#include <vector>

namespace kagami::test {
namespace {

constexpr std::uint32_t kFrames = 120;
constexpr std::uint32_t kLagFrames = 16;
constexpr double kFramesPerSecond = 165.0;
constexpr std::uint32_t kFloor = 0; ///< Instance.

/// A floor with a plinth, three small lamps, and a figure of five boxes that runs along +X at
/// 4 m/s with swinging legs. The sun comes from ahead of it, so its shadow trails.
struct RunScene {
    std::array<renderer::InstanceDesc, 10> instances;
    std::array<renderer::LightDesc, 1> lights;
    renderer::CameraDesc camera;
    renderer::MeshId box;
    renderer::MaterialId cloth;

    explicit RunScene(const RendererFixture& f) : box(f.addMesh(makeBox())) {
        const renderer::MeshId sphere = f.addMesh(makeSphere(12, 24));
        const renderer::MaterialId stone = f.addMaterial(
            {.baseColorFactor = {0.55F, 0.55F, 0.53F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
        cloth = f.addMaterial(
            {.baseColorFactor = {0.7F, 0.7F, 0.7F, 1.0F}, .metallic = 0.0F, .roughness = 0.6F});
        const renderer::MaterialId glow = f.addMaterial(
            {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = {6000.0F, 5000.0F, 3000.0F}});
        const auto still = [&](std::size_t i, renderer::MeshId mesh, renderer::MaterialId material,
                               const renderer::Placement& p) {
            instances.at(i) = {.mesh = mesh, .material = material, .current = p, .previous = p};
        };
        still(kFloor, box, stone, placeAt({0.0, -0.25, 0.0}, {12.0F, 0.5F, 12.0F}));
        still(1, box, stone, placeAt({1.2, 0.25, -1.8}, {1.4F, 0.5F, 1.0F}));
        still(2, sphere, glow, placeAt({1.2, 0.9, -1.8}, {0.12F, 0.12F, 0.12F}));
        still(3, sphere, glow, placeAt({-1.8, 0.6, -1.4}, {0.12F, 0.12F, 0.12F}));
        still(4, sphere, glow, placeAt({-0.4, 0.6, 1.6}, {0.12F, 0.12F, 0.12F}));
        const Quat azimuth = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.95F);
        const Quat elevation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.85F);
        lights[0] = {.type = renderer::LightType::Directional,
                     .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, azimuth * elevation),
                     .intensity = 100000.0F,
                     .angularRadius = 0.004654F,
                     .sun = true};
        camera = cameraAt({0.0, 5.0, 5.0}, 0.7F);
        camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.78F);
        camera.ev100 = 13.2F;
    }

    /// Frame `i`; the spans point into this object.
    renderer::FrameDesc at(std::uint32_t i) {
        const auto pose = [](std::size_t part, std::uint32_t frame) {
            const double t = frame / kFramesPerSecond;
            const double x = -1.6 + (4.0 * t);
            const auto swing = static_cast<float>(0.7 * std::sin(12.0 * t));
            const auto limb = [&](double height, double side, float length, float angle) {
                // Turns about its upper end.
                const Quat turn = quatFromAxisAngle({0.0F, 0.0F, 1.0F}, angle);
                const Vec3 down = rotate(turn, {0.0F, -0.5F * length, 0.0F});
                return placeAt({x + down.x, height + down.y, side}, {0.16F, length, 0.16F}, turn);
            };
            switch (part) {
            case 0:
                return placeAt({x, 1.1, 0.0}, {0.3F, 0.6F, 0.45F});
            case 1:
                return placeAt({x, 1.6, 0.0}, {0.32F, 0.32F, 0.32F});
            case 2:
                return limb(0.85, -0.13, 0.8F, swing);
            case 3:
                return limb(0.85, 0.13, 0.8F, -swing);
            default:
                return limb(1.35, 0.33, 0.6F, swing);
            }
        };
        for (std::size_t part = 0; part < 5; ++part) {
            instances.at(5 + part) = {.mesh = box,
                                      .material = cloth,
                                      .current = pose(part, i),
                                      .previous = pose(part, i == 0 ? 0 : i - 1)};
        }
        return {.camera = camera,
                .previousCamera = camera,
                .instances = instances,
                .lights = lights,
                .environment = {.mode = renderer::EnvironmentMode::Atmosphere}};
    }
};

/// Mean of `values` over each `block` x `block` tile whose pixels all satisfy `inside`.
template <typename Inside>
std::vector<double> tileMeans(const std::vector<double>& values, std::size_t block,
                              const Inside& inside) {
    std::vector<double> out;
    for (std::size_t y = 0; y + block <= kGateExtent.height; y += block) {
        for (std::size_t x = 0; x + block <= kGateExtent.width; x += block) {
            double sum = 0.0;
            bool all = true;
            for (std::size_t k = 0; k < block * block && all; ++k) {
                const std::size_t i = ((y + (k / block)) * kGateExtent.width) + x + (k % block);
                all = inside(i);
                sum += values[i];
            }
            if (all) {
                out.push_back(sum / static_cast<double>(block * block));
            }
        }
    }
    REQUIRE(out.size() > 8);
    return out;
}

double rootMeanSquare(const std::vector<double>& values) {
    double sum = 0.0;
    for (const double v : values) {
        sum += v * v;
    }
    return std::sqrt(sum / static_cast<double>(values.size()));
}

/// Luminance of the lit floor, which is most of it.
double floorMedian(const std::vector<double>& values, const std::vector<std::uint32_t>& ids) {
    std::vector<double> floor;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (ids[i] == kFloor) {
            floor.push_back(values[i]);
        }
    }
    const auto middle = floor.begin() + static_cast<std::ptrdiff_t>(floor.size() / 2);
    std::ranges::nth_element(floor, middle);
    return *middle;
}

/// Runs the gate, in a view `orthographicHeight` meters high (0: perspective).
void runGate(float orthographicHeight) {
    RendererFixture f;
    RunScene scene(f);
    scene.camera.orthographicHeight = orthographicHeight;
    const renderer::FrameTarget target{.extent = kGateExtent};
    const auto reference = [&](std::uint32_t frame) {
        return renderConverge(*f.device, *f.renderer, scene.at(frame), target,
                              kGateReferenceFrames / 4);
    };
    const std::vector<double> before = radianceLuminance(reference(kFrames - 1 - kLagFrames));
    const std::vector<double> now = radianceLuminance(reference(kFrames - 1));

    std::vector<double> blotches;
    std::vector<double> umbra;
    double along = 0.0;
    double change = 0.0;
    // Several random sequences: the error of one varies by a third.
    for (const std::uint32_t seed : {0U, 1000U, 2000U}) {
        renderer::FrameReadback last;
        runTemporal(
            *f.device, *f.renderer, target, kFrames, [&](std::uint32_t i) { return scene.at(i); },
            [](std::uint32_t i) {
                return i + 1 == kFrames
                           ? renderer::Readback::Radiance | renderer::Readback::Visibility
                           : renderer::Readback::None;
            },
            [&](std::uint32_t, const renderer::FrameReadback& r) { last = r; }, seed);
        CHECK(nonFinite(last) == 0);
        const std::vector<double> temporal = radianceLuminance(last);
        const std::vector<std::uint32_t> ids = pixelInstances(last);

        const double lit = floorMedian(now, ids);
        std::vector<double> error(now.size());
        for (std::size_t i = 0; i < now.size(); ++i) {
            error[i] = (temporal[i] - now[i]) / lit;
            const double d = (before[i] - now[i]) / lit;
            if (ids[i] == kFloor && std::abs(d) > 0.1) {
                along += error[i] * d;
                change += d * d;
            }
        }
        const auto append = [](std::vector<double>& to, const std::vector<double>& from) {
            to.insert(to.end(), from.begin(), from.end());
        };
        append(blotches, tileMeans(error, 8, [&](std::size_t i) {
                   return ids[i] == kFloor && now[i] > 0.85 * lit && before[i] > 0.85 * lit;
               }));
        append(umbra, tileMeans(error, 4, [&](std::size_t i) {
                   return ids[i] == kFloor && now[i] < 0.4 * lit;
               }));
    }
    REQUIRE(change > 0.0);
    const double blotch = rootMeanSquare(blotches);
    const double dark = rootMeanSquare(umbra);
    const double lag = along / change;
    MESSAGE("D-d: lit floor, 8x8 blocks: " << blotch
                                           << " of its luminance; shadow, 4x4 blocks: " << dark
                                           << "; of the shadows 16 frames earlier: " << lag);
    // 0.020, 0.050 and 0.091 (2027-01-01). The network has no word of shadows that move over what
    // stands still, and lets light into them from around: 0.036 and 0.052 by itself. The rest is
    // the history of its light (networkSteadyMain), without which still images waver twice as much.
    CHECK(blotch <= 0.022);
    CHECK(dark <= 0.058);
    CHECK(lag <= 0.095);
}

/// The frame `at(kFrames - 1)`.
struct Upscaled {
    std::vector<double> now;      ///< Luminance of the reference.
    std::vector<double> temporal; ///< Upscaled from scale 0.65.
    std::vector<std::uint32_t> ids;
};

template <typename At>
Upscaled upscale(const RendererFixture& f, const At& at,
                 std::uint32_t referenceFrames = kGateReferenceFrames / 4) {
    const renderer::FrameTarget target{.extent = kGateExtent};
    std::vector<double> now = radianceLuminance(
        renderConverge(*f.device, *f.renderer, at(kFrames - 1), target, referenceFrames));
    std::vector<std::uint32_t> ids;
    runTemporal(
        *f.device, *f.renderer, target, 1, [&](std::uint32_t) { return at(kFrames - 1); },
        [](std::uint32_t) { return renderer::Readback::Visibility; },
        [&](std::uint32_t, const renderer::FrameReadback& r) { ids = pixelInstances(r); });
    std::vector<double> temporal;
    runTemporal(
        *f.device, *f.renderer, target, kFrames,
        [&](std::uint32_t i) {
            renderer::FrameDesc frame = at(i);
            frame.upscaling = renderer::Upscale{.renderScale = 0.65F};
            return frame;
        },
        [](std::uint32_t i) {
            return i + 1 == kFrames ? renderer::Readback::Radiance : renderer::Readback::None;
        },
        [&](std::uint32_t, const renderer::FrameReadback& r) { temporal = radianceLuminance(r); });
    return {.now = std::move(now), .temporal = std::move(temporal), .ids = std::move(ids)};
}

/// RMS error of upscale(f, at), relative to the lit floor, over the floor within 2 px of an edge of
/// a shadow.
template <typename At>
double edgeError(const RendererFixture& f, const At& at) {
    const auto [now, temporal, ids] = upscale(f, at);
    // Floor pixels whose 5x5 neighborhood is all floor and holds both light and shadow.
    double sum = 0.0;
    double count = 0.0;
    for (std::size_t y = 2; y + 2 < kGateExtent.height; ++y) {
        for (std::size_t x = 2; x + 2 < kGateExtent.width; ++x) {
            const std::size_t i = (y * kGateExtent.width) + x;
            double low = now[i];
            double high = now[i];
            bool floor = true;
            for (std::size_t k = 0; k < 25 && floor; ++k) {
                const std::size_t j = i + ((k / 5) * kGateExtent.width) + (k % 5) -
                                      (std::size_t{2} * kGateExtent.width) - 2;
                floor = ids[j] == kFloor;
                low = std::min(low, now[j]);
                high = std::max(high, now[j]);
            }
            if (floor && low < 0.5 * high) {
                const double error = (temporal[i] - now[i]) / high;
                sum += error * error;
                count += 1.0;
            }
        }
    }
    REQUIRE(count > 100.0);
    const double rms = std::sqrt(sum / count);
    MESSAGE("D-d: at the edges of shadows, of the lit floor: " << rms << " over " << count);
    return rms;
}

} // namespace

TEST_CASE("D-d: sunlight, sky light and shadows around a running figure") {
    runGate(0.0F);
}

TEST_CASE("D-d: sunlight, sky light and shadows in an orthographic view") {
    runGate(5.0F);
}

TEST_CASE("D-d: edges of moving shadows, upscaled") {
    // Motion vectors do not describe a shadow that runs over a still floor.
    const RendererFixture f;
    RunScene scene(f);
    // 0.209; 0.166 without the history of the network's light.
    CHECK(edgeError(f, [&](std::uint32_t i) { return scene.at(i); }) <= 0.23);
}

TEST_CASE("D-d: edges of still shadows, upscaled, under a moving camera") {
    const RendererFixture f;
    RunScene scene(f);
    const auto at = [&](std::uint32_t i) {
        renderer::FrameDesc frame = scene.at(0);
        const auto along = [&](std::uint32_t k) { return 1.5 * (k / kFramesPerSecond); };
        frame.camera.position.x += along(i);
        frame.previousCamera.position.x += along(i == 0 ? 0 : i - 1);
        return frame;
    };
    CHECK(edgeError(f, at) <= 0.16); // 0.148
}

TEST_CASE("D-d: still lines thinner than a pixel stay steady") {
    // Some phases of the jitter miss them: 0.095.
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const auto glowing = [&](float luminance) {
        return f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                              .emissive = {luminance, luminance, luminance},
                              .metallic = 0.0F});
    };
    const renderer::MaterialId dark = glowing(0.01F);
    const renderer::MaterialId bright = glowing(0.4F);
    std::array<renderer::InstanceDesc, 6> instances;
    for (std::size_t i = 0; i < instances.size(); ++i) {
        // A wall, and lines 0.4 internal pixels wide in front of it, at several angles.
        const auto line = static_cast<float>(i) - 1.0F;
        const renderer::Placement place =
            i == 0 ? placeAt({}, {10.0F, 10.0F, 1.0F})
                   : placeAt({-0.8 + (0.4 * line), 0.0, 0.01}, {0.014F, 1.6F, 1.0F},
                             quatFromAxisAngle({0.0F, 0.0F, 1.0F}, 0.04F + (0.08F * line)));
        instances.at(i) = {
            .mesh = quad, .material = i == 0 ? dark : bright, .current = place, .previous = place};
    }
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0}, 0.7F);
    const renderer::FrameDesc frame{.camera = camera,
                                    .previousCamera = camera,
                                    .instances = instances,
                                    .directLighting = false,
                                    .indirectLighting = false,
                                    .upscaling = renderer::Upscale{.renderScale = 0.5F}};
    constexpr std::uint32_t kPhases = 32; // Of the jitter at half the resolution.
    constexpr std::uint32_t kSettled = 2 * kPhases;
    std::vector<double> sum;
    std::vector<double> squares;
    runTemporal(
        *f.device, *f.renderer, {.extent = {.width = 128, .height = 128}}, kSettled + kPhases,
        [&](std::uint32_t) { return frame; },
        [](std::uint32_t i) {
            return i >= kSettled ? renderer::Readback::Radiance : renderer::Readback::None;
        },
        [&](std::uint32_t, const renderer::FrameReadback& r) {
            const std::vector<double> now = radianceLuminance(r);
            sum.resize(now.size());
            squares.resize(now.size());
            for (std::size_t i = 0; i < now.size(); ++i) {
                sum[i] += now[i];
                squares[i] += now[i] * now[i];
            }
        });
    double variance = 0.0;
    double power = 0.0; // Of the lines over the wall.
    for (std::size_t i = 0; i < sum.size(); ++i) {
        const double mean = sum[i] / kPhases;
        variance += std::max((squares[i] / kPhases) - (mean * mean), 0.0);
        power += (mean - 0.01) * (mean - 0.01);
    }
    REQUIRE(power > 0.0);
    const double flicker = std::sqrt(variance / power);
    MESSAGE("D-d: flicker of still thin lines, of their light: " << flicker);
    CHECK(flicker <= 0.15);
}

TEST_CASE("D-d: still penumbrae beside something that moves") {
    // The indirect light of the penumbrae changes, their direct light does not: 0.062 with one mark
    // for both, now 0.042.
    const RendererFixture f;
    RunScene scene(f);
    scene.lights[0].angularRadius = 0.01F;
    const Quat sun = scene.lights[0].placement.rotation;
    const Vec3 above = rotate(sun, {0.0F, 0.0F, 12.0F});
    const renderer::Placement board =
        placeAt({above.x + 0.5, above.y, above.z + 0.5}, {1.0F, 4.0F, 0.02F}, sun);
    const auto at = [&](std::uint32_t i) {
        const renderer::FrameDesc frame = scene.at(0);
        // The figure's boxes as a board 12 m towards the sun and a slab that swings beside its
        // shadow, with its own shadow behind it.
        for (std::size_t part = 5; part < 10; ++part) {
            scene.instances.at(part).current = scene.instances.at(part).previous = board;
        }
        const auto swing = [](std::uint32_t k) {
            const double t = k / kFramesPerSecond;
            return placeAt({-3.0, 0.5 + (0.2 * std::sin(12.0 * t)), 1.0}, {0.05F, 1.0F, 2.0F});
        };
        scene.instances.back().current = swing(i);
        scene.instances.back().previous = swing(i == 0 ? 0 : i - 1);
        return frame;
    };
    const auto [now, temporal, ids] = upscale(f, at, 4 * kGateReferenceFrames);
    const double lit = floorMedian(now, ids);
    std::vector<double> errors;
    for (std::size_t i = 0; i < now.size(); ++i) {
        if (ids[i] == kFloor && now[i] > 0.35 * lit && now[i] < 0.75 * lit) {
            errors.push_back((temporal[i] - now[i]) / lit);
        }
    }
    REQUIRE(errors.size() > 100);
    const double rms = rootMeanSquare(errors);
    MESSAGE("D-d: in still penumbrae, of the lit floor: " << rms << " over " << errors.size());
    CHECK(rms <= 0.105); // 0.092: the network narrows them.
}

namespace {

constexpr std::uint32_t kShadowWarmup = 64;
constexpr std::array kRecoveryFrames{1U, 2U, 4U, 8U, 16U};
constexpr platform::Extent kShadowExtent{.width = 240, .height = 144};
constexpr float kShadowViewHeight = 4.0F;

// The sun is at 45 degrees and the boards' centers project onto the floor at z = 0.
// The inner half-meter of each region stays clear of the silhouettes and penumbrae.
std::vector<bool> shadowRegion(double center) {
    constexpr double kPixel = kShadowViewHeight / kShadowExtent.height;
    std::vector<bool> mask(std::size_t{kShadowExtent.width} * kShadowExtent.height);
    for (std::size_t y = 0; y < kShadowExtent.height; ++y) {
        for (std::size_t x = 0; x < kShadowExtent.width; ++x) {
            const double worldX =
                (static_cast<double>(x) + 0.5 - (kShadowExtent.width / 2.0)) * kPixel;
            const double worldZ =
                (static_cast<double>(y) + 0.5 - (kShadowExtent.height / 2.0)) * kPixel;
            mask[(y * kShadowExtent.width) + x] =
                std::abs(worldX - center) < 0.25 && std::abs(worldZ) < 0.25;
        }
    }
    return mask;
}

/// makeBox() with every face split into kBoardCells² quads. On the boards below these are 1.2 cm
/// wide, less than the sun's disk spreads its rays there: two rays of one pixel seldom meet the
/// same triangle.
MeshBuffers makeFineBox() {
    constexpr std::uint32_t kBoardCells = 128;
    const MeshBuffers box = makeBox();
    MeshBuffers fine;
    for (std::size_t face = 0; face < box.vertices.size(); face += 4) {
        const gpu::MeshVertex& corner = box.vertices[face];
        const auto along = [&](std::size_t other, float t) {
            const gpu::Float3& p = box.vertices[face + other].position;
            return Vec3{p.x - corner.position.x, p.y - corner.position.y, p.z - corner.position.z} *
                   t;
        };
        const auto base = static_cast<std::uint32_t>(fine.vertices.size());
        for (std::uint32_t y = 0; y <= kBoardCells; ++y) {
            for (std::uint32_t x = 0; x <= kBoardCells; ++x) {
                const Vec3 offset = along(1, static_cast<float>(x) / kBoardCells) +
                                    along(3, static_cast<float>(y) / kBoardCells);
                gpu::MeshVertex vertex = corner;
                vertex.position = {corner.position.x + offset.x, corner.position.y + offset.y,
                                   corner.position.z + offset.z};
                fine.vertices.push_back(vertex);
            }
        }
        constexpr std::uint32_t kRow = kBoardCells + 1;
        for (std::uint32_t y = 0; y < kBoardCells; ++y) {
            for (std::uint32_t x = 0; x < kBoardCells; ++x) {
                const std::uint32_t i = base + (y * kRow) + x;
                fine.indices.insert(fine.indices.end(),
                                    {i, i + 1, i + kRow + 1, i, i + kRow + 1, i + kRow});
            }
        }
    }
    return fine;
}

void checkDirectionalRecovery(const RendererFixture& f,
                              const std::function<renderer::FrameDesc(std::uint32_t)>& at,
                              renderer::Upscaling upscaling) {
    const renderer::FrameTarget target{.extent = kShadowExtent};
    const auto uncovered = shadowRegion(-2.0);
    const auto lit = shadowRegion(0.0);
    const auto shadow = shadowRegion(2.0);
    const auto reference = [&](std::uint32_t i) {
        return radianceLuminance(renderConverge(*f.device, *f.renderer, at(i), target, 64));
    };
    const auto before = reference(kShadowWarmup - 1);
    // At both final poses all three regions have the same visibility as at frame 4.
    const auto after = reference(kShadowWarmup + kRecoveryFrames.back() - 1);
    const double light = maskedMean(after, lit);
    REQUIRE(light > 0.0);
    REQUIRE(maskedMean(before, uncovered) < 0.01 * light);
    const double uncoveredLight = maskedMean(after, uncovered);
    REQUIRE(uncoveredLight > 0.95 * light);
    REQUIRE(maskedMean(after, shadow) < 0.01 * light);

    runTemporal(
        *f.device, *f.renderer, target, kShadowWarmup + kRecoveryFrames.back(),
        [&](std::uint32_t i) {
            auto frame = at(i);
            frame.upscaling = upscaling;
            return frame;
        },
        [](std::uint32_t i) {
            if (i + 1 < kShadowWarmup) {
                return renderer::Readback::None;
            }
            const std::uint32_t recovery = i + 1 - kShadowWarmup;
            return recovery == 0 || std::ranges::binary_search(kRecoveryFrames, recovery)
                       ? renderer::Readback::Radiance
                       : renderer::Readback::None;
        },
        [&](std::uint32_t i, const renderer::FrameReadback& readback) {
            const auto now = radianceLuminance(readback);
            REQUIRE(now.size() == after.size());
            const auto recovery = i + 1 - kShadowWarmup;
            const double ratio = maskedMean(now, uncovered) / uncoveredLight;
            const double litRatio = maskedMean(now, lit) / light;
            const double shadowRatio = maskedMean(now, shadow) / light;
            MESSAGE("D-d: recovery frame " << recovery << ", uncovered " << ratio << ", always lit "
                                           << litRatio << ", always shadowed " << shadowRatio);
            CHECK(litRatio >= 0.95);
            CHECK(litRatio <= 1.05);
            CHECK(shadowRatio < 0.02);
            if (recovery == 0) {
                CHECK(ratio < 0.02);
            }
            if (recovery == 4) {
                CHECK(ratio >= 0.95);
                CHECK(ratio <= 1.05);
            }
        });
}

} // namespace

TEST_CASE("D-d: a moving blocker uncovers a stationary sun") {
    const RendererFixture f;
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::MeshId fine = f.addMesh(makeFineBox());
    const renderer::MaterialId matte = f.addMaterial({.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F},
                                                      .metallic = 0.0F,
                                                      .roughness = 1.0F,
                                                      .specular = 0.0F});
    const renderer::Placement floor = placeAt({0.0, -0.1, 0.0}, {12.0F, 0.2F, 8.0F});
    const renderer::Placement wall = placeAt({5.0, 2.0, 0.0}, {0.2F, 4.0F, 8.0F});
    const auto board = [](double x) { return placeAt({x, 4.0, 4.0}, {1.5F, 0.1F, 1.5F}); };
    std::array instances{
        renderer::InstanceDesc{.mesh = box, .material = matte, .current = floor, .previous = floor},
        renderer::InstanceDesc{.mesh = fine, .material = matte},
        renderer::InstanceDesc{
            .mesh = fine, .material = matte, .current = board(2.0), .previous = board(2.0)},
        renderer::InstanceDesc{.mesh = box, .material = matte},
        renderer::InstanceDesc{.mesh = box, .material = matte, .current = wall, .previous = wall}};
    const Vec3 xAxis{1.0F, 0.0F, 0.0F};
    // The still wall keeps the first light, which shines from +X, off the whole view: its blocker
    // must not hide that of the sun.
    const std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional,
                            .placement = placeAt({}, {1.0F, 1.0F, 1.0F},
                                                 quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.5F * kPi) *
                                                     quatFromAxisAngle(xAxis, -0.25F)),
                            .intensity = 20000.0F,
                            .angularRadius = 0.004654F},
        renderer::LightDesc{
            .type = renderer::LightType::Directional,
            .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, quatFromAxisAngle(xAxis, -0.25F * kPi)),
            .intensity = 100000.0F,
            .angularRadius = 0.004654F,
            .sun = true}};
    renderer::CameraDesc camera = cameraAt({0.0, 3.0, 0.0});
    camera.rotation = quatFromAxisAngle(xAxis, -0.5F * kPi);
    camera.orthographicHeight = kShadowViewHeight;
    camera.ev100 = 13.2F;
    for (const bool sweep : {false, true}) {
        CAPTURE(sweep);
        const auto at = [&](std::uint32_t i) {
            const auto pose = [&](std::uint32_t frame) {
                if (frame < kShadowWarmup) {
                    return board(-2.0);
                }
                const double advance = sweep ? 1.2 + (0.09 * (frame - kShadowWarmup)) : 2.0;
                return board(-2.0 - advance);
            };
            const auto neighbor = [&](std::uint32_t frame) {
                return placeAt({2.9, 4.0, 4.0 + (0.15 * std::sin(0.2 * frame))},
                               {0.12F, 0.1F, 1.5F});
            };
            const std::uint32_t previous = i == 0 ? 0 : i - 1;
            instances[1].current = pose(i);
            instances[1].previous = pose(previous);
            instances[3].current = neighbor(i);
            instances[3].previous = neighbor(previous);
            return renderer::FrameDesc{.camera = camera,
                                       .previousCamera = camera,
                                       .instances = instances,
                                       .lights = lights,
                                       .indirectLighting = false};
        };
        {
            INFO("native, no jitter");
            checkDirectionalRecovery(f, at, renderer::NoUpscale{});
        }
        {
            INFO("scale 0.65");
            checkDirectionalRecovery(f, at, renderer::Upscale{.renderScale = 0.65F});
        }
    }
}

TEST_CASE("D-d: a lamp that its cover uncovers lights the room at once") {
    // A cover hides the lamp for 40 frames, then shrinks in one. The histories are full of the
    // dark.
    const RendererFixture f;
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::MeshId sphere = f.addMesh(makeSphere(12, 24));
    const renderer::MaterialId stone = f.addMaterial(
        {.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::MaterialId glow = f.addMaterial(
        {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = {800.0F, 800.0F, 800.0F}});
    constexpr std::uint32_t kCovered = 40;
    const auto cover = [](std::uint32_t i) {
        const float size = i < kCovered ? 0.4F : 0.02F;
        return placeAt({-0.8, 1.2, -1.6}, {size, size, size});
    };
    std::array<renderer::InstanceDesc, 4> instances{};
    const auto put = [&](std::size_t slot, renderer::MeshId mesh, renderer::MaterialId material,
                         const renderer::Placement& now, const renderer::Placement& before) {
        instances.at(slot) = {
            .mesh = mesh, .material = material, .current = now, .previous = before};
    };
    const renderer::Placement floor = placeAt({0.0, -0.1, -1.5}, {6.0F, 0.2F, 5.0F});
    const renderer::Placement wall = placeAt({0.0, 1.5, -3.6}, {6.0F, 3.0F, 0.2F});
    const renderer::Placement lamp = placeAt({-0.8, 1.2, -1.6}, {0.15F, 0.15F, 0.15F});
    renderer::CameraDesc camera = cameraAt({0.0, 1.4, 1.5});
    camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.3F);
    const auto at = [&](std::uint32_t i) {
        put(0, box, stone, floor, floor);
        put(1, box, stone, wall, wall);
        put(2, sphere, glow, lamp, lamp);
        put(3, box, stone, cover(i), cover(i == 0 ? 0 : i - 1));
        return renderer::FrameDesc{.camera = camera,
                                   .previousCamera = camera,
                                   .instances = instances,
                                   .indirectLighting = false};
    };
    const renderer::FrameTarget target{.extent = kGateExtent,
                                       .readbacks = renderer::Readback::Radiance};
    const std::vector<double> lit = radianceLuminance(
        renderConverge(*f.device, *f.renderer, at(kCovered + 1), target, kGateReferenceFrames / 4));
    constexpr std::uint32_t kAfter = 4;
    std::vector<double> now;
    runTemporal(
        *f.device, *f.renderer, target, kCovered + kAfter, at,
        [](std::uint32_t i) {
            return i + 1 == kCovered + kAfter ? renderer::Readback::Radiance
                                              : renderer::Readback::None;
        },
        [&](std::uint32_t, const renderer::FrameReadback& r) { now = radianceLuminance(r); });
    // Without the lamp itself, which is far brighter.
    double sum = 0.0;
    double expected = 0.0;
    for (std::size_t i = 0; i < lit.size(); ++i) {
        if (lit[i] < 100.0) {
            sum += now[i];
            expected += lit[i];
        }
    }
    const double ratio = sum / expected;
    MESSAGE("D-d: light of an uncovered lamp after " << kAfter << " frames: " << ratio);
    CHECK(ratio >= 0.95);
    CHECK(ratio <= 1.05);
}

TEST_CASE("D-d: a shade in front of a mirror keeps its light beside something that moves") {
    // Seen flat, the floor shows much of its light through its gloss, with rays that find the sky
    // in the mirror now and then. The sphere turns on the spot: it changes no light, but marks the
    // rays that hit it.
    const RendererFixture f;
    const renderer::MaterialId stone = f.addMaterial(
        {.baseColorFactor = {0.45F, 0.45F, 0.45F, 1.0F}, .metallic = 0.0F, .roughness = 0.7F});
    const renderer::MaterialId mirror = f.addMaterial(
        {.baseColorFactor = {1.0F, 1.0F, 1.0F, 1.0F}, .metallic = 1.0F, .roughness = 0.0F});
    const Vec3 x{1.0F, 0.0F, 0.0F};
    const Vec3 y{0.0F, 1.0F, 0.0F};
    const renderer::Placement floor = placeAt({0.0, -0.25, 0.0}, {40.0F, 0.5F, 40.0F});
    const renderer::Placement panel = placeAt({0.0, 2.0, -1.6}, {10.0F, 4.0F, 1.0F});
    const auto turned = [&](std::uint32_t i) {
        return placeAt({-1.4, 0.5, -0.4}, {0.5F, 0.5F, 0.5F},
                       quatFromAxisAngle(y, 0.05F * static_cast<float>(i)));
    };
    std::array instances{
        renderer::InstanceDesc{
            .mesh = f.addMesh(makeBox()), .material = stone, .current = floor, .previous = floor},
        renderer::InstanceDesc{
            .mesh = f.addMesh(makeQuad()), .material = mirror, .current = panel, .previous = panel},
        renderer::InstanceDesc{.mesh = f.addMesh(makeSphere(24, 48)), .material = stone}};
    // From behind the mirror.
    const std::array lights{renderer::LightDesc{
        .type = renderer::LightType::Directional,
        .placement = placeAt({}, {1.0F, 1.0F, 1.0F},
                             quatFromAxisAngle(y, kPi) * quatFromAxisAngle(x, -0.7F)),
        .intensity = 100000.0F,
        .angularRadius = 0.004654F,
        .sun = true}};
    renderer::CameraDesc camera = cameraAt({0.0, 0.85, 2.4}, 0.25F);
    camera.rotation = quatFromAxisAngle(x, -0.42F);
    camera.ev100 = 12.0F;
    const auto at = [&](std::uint32_t i) {
        instances.back().current = turned(i);
        instances.back().previous = turned(i == 0 ? 0 : i - 1);
        return renderer::FrameDesc{.camera = camera,
                                   .previousCamera = camera,
                                   .instances = instances,
                                   .lights = lights,
                                   .environment = {.mode = renderer::EnvironmentMode::Atmosphere}};
    };
    const renderer::FrameTarget target{.extent = {.width = 128, .height = 64},
                                       .readbacks = renderer::Readback::Radiance};
    const auto sum = [](const renderer::FrameReadback& r) {
        const std::vector<double> l = radianceLuminance(r);
        return std::accumulate(l.begin(), l.end(), 0.0);
    };
    const double reference = sum(renderConverge(*f.device, *f.renderer, at(0), target, 1024));
    constexpr std::uint32_t kMovingFrames = 64;
    constexpr std::uint32_t kMean = 16;
    double moving = 0.0;
    runTemporal(
        *f.device, *f.renderer, target, kMovingFrames, at,
        [](std::uint32_t i) {
            return i >= kMovingFrames - kMean ? renderer::Readback::Radiance
                                              : renderer::Readback::None;
        },
        [&](std::uint32_t, const renderer::FrameReadback& r) { moving += sum(r) / kMean; });
    const double ratio = moving / reference;
    MESSAGE("D-d: light of the shade over the reference " << ratio);
    CHECK(ratio >= 0.975);
    CHECK(ratio <= 1.06); // 1.046, 0.999 in Mean frames: the network lifts such a shade.
}

TEST_CASE("D-d: a board that comes towards the camera keeps its history") {
    // By 1.5 to 3 % of its distance per frame, which is over the tolerance of the plane test.
    const RendererFixture f;
    const renderer::MaterialId matte = f.addMaterial(
        {.baseColorFactor = {0.6F, 0.6F, 0.6F, 1.0F}, .metallic = 0.0F, .roughness = 1.0F});
    std::array instances{renderer::InstanceDesc{.mesh = f.addMesh(makeBox()), .material = matte}};
    // From behind the board.
    const std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional,
                            .placement = placeAt({}, {1.0F, 1.0F, 1.0F},
                                                 quatFromAxisAngle({0.0F, 1.0F, 0.0F}, kPi) *
                                                     quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.7F)),
                            .intensity = 100000.0F,
                            .sun = true}};
    renderer::CameraDesc camera = cameraAt({0.0, 2.0, 0.0}, 0.6F);
    camera.ev100 = 12.0F;
    constexpr std::uint32_t kApproach = 40;
    const renderer::FrameTarget target{.extent = {.width = 128, .height = 64},
                                       .readbacks = renderer::Readback::Radiance};
    // Sky light alone falls evenly on it, so what varies over the view is noise.
    const auto noise = [&](double step) {
        const auto at = [&](std::uint32_t i) {
            const auto pose = [&](std::uint32_t frame) {
                return placeAt({0.0, 2.0, -2.0 - (step * (kApproach - 1 - frame))},
                               {12.0F, 12.0F, 0.1F});
            };
            instances[0].current = pose(i);
            instances[0].previous = pose(i == 0 ? 0 : i - 1);
            return renderer::FrameDesc{
                .camera = camera,
                .previousCamera = camera,
                .instances = instances,
                .lights = lights,
                .environment = {.mode = renderer::EnvironmentMode::Atmosphere}};
        };
        std::vector<double> light;
        runTemporal(
            *f.device, *f.renderer, target, kApproach, at,
            [&](std::uint32_t i) {
                return i + 1 == kApproach ? renderer::Readback::Radiance : renderer::Readback::None;
            },
            [&](std::uint32_t, const renderer::FrameReadback& r) { light = radianceLuminance(r); });
        const double mean =
            std::accumulate(light.begin(), light.end(), 0.0) / static_cast<double>(light.size());
        REQUIRE(mean > 0.0);
        std::ranges::for_each(light, [&](double& v) { v = (v / mean) - 1.0; });
        return rootMeanSquare(light);
    };
    const double still = noise(0.0);
    const double moving = noise(0.06);
    MESSAGE("D-d: noise of a board that comes closer " << moving << ", at rest " << still);
    CHECK(moving <=
          1.5 * still); // 1.08; 2.3 if the change of depth leaves out the motion of the board.
}

} // namespace kagami::test

// SPDX-License-Identifier: Apache-2.0
// Environment maps (docs/rendering.md §4.4): their orientation on screen, the furnace, and the
// light of a small bright sun on a wall and on a small scene, in the reference and real-time paths.
#include "cook_environment.hpp"
#include "hdr_file.hpp"
#include "ldr_flip_rgba.hpp"
#include "renderer_fixtures.hpp"
#include "renderer_test_access.hpp"
#include "temporal_gate.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::Readback;

constexpr double kPiD = std::numbers::pi;
constexpr int kWidth = 512;
constexpr int kHeight = 256;
constexpr float kRotation = 0.7F;
constexpr float kWhite = 0.998046875F; // Exact in an .hdr.

/// The world direction of the center of texel (x, y) of a map turned by `rotation` about +Y.
[[nodiscard]] std::array<double, 3> directionOf(int x, int y, double rotation) {
    const double phi = (2.0 * kPiD * (((x + 0.5) / kWidth) - 0.5)) - rotation;
    const double theta = kPiD * (y + 0.5) / kHeight;
    return {std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi)};
}

template <typename Value>
[[nodiscard]] renderer::EnvironmentDesc upload(const RendererFixture& f, float rotation,
                                               const Value& radiance) {
    const auto map = value(cooker::cookEnvironment(hdrOf(kWidth, kHeight, radiance), nullptr),
                           "cookEnvironment");
    const auto image = value(f.renderer->addImage({.width = map.image.width,
                                                   .height = map.image.height,
                                                   .format = rhi::Format::Bc6hUfloat,
                                                   .mips = map.image.levels,
                                                   .name = "environment"}),
                             "addImage");
    const std::vector<std::byte> texels = renderer::environmentTable(map.environment.weights);
    const auto table = value(f.renderer->addImage({.width = gpu::kEnvironmentTableWidth,
                                                   .height = gpu::kEnvironmentTableHeight,
                                                   .format = rhi::Format::Rgba32Float,
                                                   .mips = std::span(&texels, 1),
                                                   .name = "environment_table"}),
                             "addImage");
    return {.mode = renderer::EnvironmentMode::Map,
            .map = image,
            .table = table,
            .scale = map.environment.radianceScale,
            .rotation = rotation};
}

/// Mean of the three channels over the frame.
[[nodiscard]] double meanOf(const renderer::FrameReadback& r) {
    double sum = 0.0;
    const std::size_t pixels = std::size_t{r.width} * r.height;
    for (std::size_t p = 0; p < pixels; ++p) {
        for (std::size_t c = 0; c < 3; ++c) {
            sum += r.radiance[(p * 4) + c];
        }
    }
    return sum / (3.0 * static_cast<double>(pixels));
}

} // namespace

TEST_CASE("an environment map shows each texel in its direction") {
    const RendererFixture f;
    // Smooth, and different in every direction the test looks at.
    const auto radiance = [](int x, int y) {
        return 2.0F + std::sin(2.0F * kPi * static_cast<float>(x) / kWidth) +
               (0.01F * static_cast<float>(y));
    };
    const renderer::EnvironmentDesc environment = upload(f, kRotation, radiance);
    for (const std::array<int, 2>& texel :
         {std::array{40, 60}, {200, 100}, {300, 128}, {420, 200}, {500, 30}, {511, 128}}) {
        const std::array<double, 3> d = directionOf(texel[0], texel[1], kRotation);
        renderer::CameraDesc camera = cameraAt({}, 1e-4F);
        // Yaw about +Y, then pitch: the view starts along -Z.
        camera.rotation =
            quatFromAxisAngle({0.0F, 1.0F, 0.0F}, static_cast<float>(std::atan2(-d[0], -d[2]))) *
            quatFromAxisAngle({1.0F, 0.0F, 0.0F}, static_cast<float>(std::asin(d[1])));
        const renderer::FrameDesc frame{
            .camera = camera, .previousCamera = camera, .environment = environment};
        const auto r =
            f.render(frame, {.extent = {.width = 8, .height = 8}, .readbacks = Readback::Radiance});
        CAPTURE(texel[0]);
        CAPTURE(texel[1]);
        CHECK(meanOf(r) == doctest::Approx(radiance(texel[0], texel[1])).epsilon(0.02));
    }
}

TEST_CASE("white furnace: a white environment map lights a sphere like the uniform environment") {
    for (const Accumulation accumulation :
         {Accumulation::Converge, Accumulation::Mean, Accumulation::Temporal}) {
        const RendererFixture f;
        const renderer::MeshId sphere = f.addMesh(makeSphere(48, 96));
        const renderer::MaterialId white = f.addMaterial(
            {.baseColorFactor = {1.0F, 1.0F, 1.0F, 1.0F}, .metallic = 0.0F, .specular = 0.0F});
        const renderer::Placement place = placeAt({});
        const std::array instances{renderer::InstanceDesc{
            .mesh = sphere, .material = white, .current = place, .previous = place}};
        const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 2.0}, 0.3F); // Only the sphere.
        const renderer::FrameDesc frame{.camera = camera,
                                        .previousCamera = camera,
                                        .instances = instances,
                                        .environment =
                                            upload(f, 0.0F, [](int, int) { return kWhite; }),
                                        .accumulation = accumulation,
                                        .giBlock = 1};
        const double mean = meanOf(f.render(
            frame, {.extent = {.width = 64, .height = 64}, .readbacks = Readback::Radiance}, 256));
        CAPTURE(static_cast<int>(accumulation));
        if (accumulation == Accumulation::Temporal) {
            renderer::RendererTestAccess::requireOidn(*f.renderer);
        }
        MESSAGE("furnace mean " << mean << ", mode " << static_cast<int>(accumulation)
                                << ", 256 frames, native, GI block 1");
        // Pretrained int8 OIDN 3 drifts ~+3% on uniform 64x64 views (#579); Converge/Mean keep 1%.
        const double limit = accumulation == Accumulation::Temporal ? 0.05 : 0.01;
        CHECK(std::abs((mean / kWhite) - 1.0) <= limit); // The A5a criterion.
    }
}

TEST_CASE("the small sun of an environment map lights a wall") {
    constexpr float kAlbedo = 0.5F;
    // A dim sky and a sun of 2 x 2 texels (about 1.4 degrees), 40 degrees off the wall's normal and
    // 30 above the horizon once the map is turned.
    const double column = (((0.5 * kPiD) - (40.0 * kPiD / 180.0) + kRotation) / (2.0 * kPiD)) + 0.5;
    const int sunX = static_cast<int>(column * kWidth);
    constexpr int kSunY = kHeight / 3;
    const auto radiance = [&](int x, int y) {
        const bool sun = (x == sunX || x == sunX + 1) && (y == kSunY || y == kSunY + 1);
        return sun ? 60000.0F : 2.0F;
    };
    double irradiance = 0.0;
    for (int y = 0; y < kHeight; ++y) {
        const double solidAngle =
            (std::cos(kPiD * y / kHeight) - std::cos(kPiD * (y + 1) / kHeight)) * 2.0 * kPiD /
            kWidth;
        for (int x = 0; x < kWidth; ++x) {
            const double cosine = directionOf(x, y, kRotation)[2]; // The wall faces +Z.
            irradiance += radiance(x, y) * std::max(cosine, 0.0) * solidAngle;
        }
    }
    const double expected = irradiance * kAlbedo / kPiD;
    const auto render = [&](Accumulation accumulation, std::uint32_t frames) {
        const RendererFixture f;
        const renderer::MeshId quad = f.addMesh(makeQuad());
        const renderer::MaterialId gray =
            f.addMaterial({.baseColorFactor = {kAlbedo, kAlbedo, kAlbedo, 1.0F},
                           .metallic = 0.0F,
                           .specular = 0.0F});
        const renderer::Placement place = placeAt({}, {400.0F, 400.0F, 1.0F});
        const std::array instances{renderer::InstanceDesc{
            .mesh = quad, .material = gray, .current = place, .previous = place}};
        const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0}, 0.5F);
        const renderer::FrameDesc frame{.camera = camera,
                                        .previousCamera = camera,
                                        .instances = instances,
                                        .environment = upload(f, kRotation, radiance),
                                        .accumulation = accumulation};
        return meanOf(f.render(
            frame, {.extent = {.width = 32, .height = 32}, .readbacks = Readback::Radiance},
            frames));
    };
    const double reference = render(Accumulation::Converge, 256);
    MESSAGE("reference / expected " << reference / expected);
    CHECK(std::abs((reference / expected) - 1.0) <= 0.03);
    const double realtime = render(Accumulation::Temporal, 64);
    MESSAGE("real-time / expected " << realtime / expected);
    CHECK(std::abs((realtime / expected) - 1.0) <= 0.05);
}

TEST_CASE("metal sends the light of an environment map into its shade as in the reference") {
    // A tenth of a radian around `bright` outshines the rest of the map; a metal wall reflects it
    // to the floor in front. Its GI rays that leave the wall by the lobe and miss share that light
    // with the samples of the map: on a mirror the rays bring nearly all of it, on rough metal both
    // do.
    constexpr std::array<double, 3> kBright{-0.8, 0.6, 0.0};
    const auto radiance = [&](int x, int y) {
        const std::array<double, 3> d = directionOf(x, y, kRotation);
        const double cosine = (d[0] * kBright[0]) + (d[1] * kBright[1]) + (d[2] * kBright[2]);
        return cosine > std::cos(0.1) ? 100.0F : 0.5F;
    };
    const auto render = [&](float roughness, bool wall, Accumulation accumulation,
                            std::uint32_t frames) {
        const RendererFixture f;
        const renderer::MeshId quad = f.addMesh(makeQuad());
        const renderer::MaterialId gray = f.addMaterial(
            {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
        const renderer::MaterialId metal =
            f.addMaterial({.baseColorFactor = {1.0F, 1.0F, 1.0F, 1.0F},
                           .metallic = 1.0F,
                           .roughness = roughness});
        const renderer::Placement floor =
            placeAt({}, {40.0F, 40.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi));
        const renderer::Placement panel =
            placeAt({0.0, 2.0, 0.0}, {10.0F, 4.0F, 1.0F}, // Faces -X.
                    quatFromAxisAngle({0.0F, 1.0F, 0.0F}, -0.5F * kPi));
        const std::array instances{
            renderer::InstanceDesc{
                .mesh = quad, .material = gray, .current = floor, .previous = floor},
            renderer::InstanceDesc{
                .mesh = quad, .material = metal, .current = panel, .previous = panel}};
        // Straight down, on nothing but the floor.
        renderer::CameraDesc camera = cameraAt({-1.5, 1.5, 0.0}, 0.9F);
        camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi);
        const renderer::FrameDesc frame{.camera = camera,
                                        .previousCamera = camera,
                                        .instances = std::span(instances).first(wall ? 2 : 1),
                                        .environment = upload(f, kRotation, radiance),
                                        .accumulation = accumulation,
                                        .giBlock = 1};
        const double mean = meanOf(f.render(
            frame, {.extent = {.width = 32, .height = 32}, .readbacks = Readback::Radiance},
            frames));
        if (accumulation == Accumulation::Temporal) {
            renderer::RendererTestAccess::requireOidn(*f.renderer);
        }
        return mean;
    };
    const double open = render(0.0F, false, Accumulation::Converge, 256);
    for (const float roughness : {0.0F, 0.3F}) {
        const double reference = render(roughness, true, Accumulation::Converge, 1024);
        const double mean = render(roughness, true, Accumulation::Mean, 512);
        const double temporal = render(roughness, true, Accumulation::Temporal, 64);
        CAPTURE(roughness);
        MESSAGE("with / without the wall "
                << reference / open << ", Mean (512) / reference " << mean / reference
                << ", OIDN (64, native, GI block 1) / reference " << temporal / reference);
        CHECK(reference > 1.3 * open); // The wall does send light to the floor.
        CHECK(std::abs((mean / reference) - 1.0) <= 0.05);
        // At 32x32, #579 measured -11.9% for smooth metal and -5.8% at roughness 0.3.
        const double limit = roughness == 0.0F ? 0.15 : 0.08;
        CHECK(std::abs((temporal / reference) - 1.0) <= limit);
    }
}

TEST_CASE("the small sun of an environment map shines on smooth lobes without fireflies") {
    // Rays drawn from such a lobe meet the sun by chance alone, samples of the map every time.
    constexpr platform::Extent kExtent{.width = 128, .height = 128};
    const RendererFixture f;
    const auto radiance = [](int x, int y) {
        return (x == 320 || x == 321) && (y == 64 || y == 65) ? 8000.0F : 0.2F;
    };
    const renderer::EnvironmentDesc environment = upload(f, 0.0F, radiance);
    const renderer::MeshId sphere = f.addMesh(makeSphere(64, 128));
    const auto check = [&](std::string_view name, const renderer::MaterialDesc& material) {
        const renderer::Placement at = placeAt({0.0, 0.0, -3.0}, {1.0F, 1.0F, 1.0F});
        const std::array instances{renderer::InstanceDesc{
            .mesh = sphere, .material = f.addMaterial(material), .current = at, .previous = at}};
        const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 0.0}, 0.7F);
        renderer::FrameDesc frame{.camera = camera,
                                  .previousCamera = camera,
                                  .instances = instances,
                                  .environment = environment,
                                  .accumulation = Accumulation::Converge};
        const renderer::FrameTarget target{.extent = kExtent,
                                           .readbacks = Readback::Display | Readback::Radiance};
        const renderer::FrameReadback reference = f.render(frame, target, 1024);
        frame.accumulation = Accumulation::Temporal;
        const renderer::FrameReadback realtime = f.render(frame, target, 64);
        const double flip = meanFlip(displayBytes(reference), displayBytes(realtime), kExtent.width,
                                     kExtent.height);
        const double ratio = meanOf(realtime) / meanOf(reference);
        MESSAGE(name << ": mean FLIP " << flip << ", mean radiance over the reference " << ratio);
        // 0.013 for the metal and 0.046 for the coat, 0.025 in Mean frames: the network blurs the
        // reflection in a coat over a diffuse surface, which has the motion and depth of the
        // latter.
        CHECK(flip <= 0.055);
        CHECK(std::abs(ratio - 1.0) <= 0.05);
    };
    check("metal",
          {.baseColorFactor = {0.9F, 0.8F, 0.6F, 1.0F}, .metallic = 1.0F, .roughness = 0.15F});
    check("coat", {.baseColorFactor = {0.4F, 0.1F, 0.1F, 1.0F},
                   .metallic = 0.0F,
                   .roughness = 0.6F,
                   .clearcoat = 1.0F,
                   .clearcoatRoughness = 0.15F});
}

TEST_CASE("an environment map with a small sun: the real-time path against the reference") {
    constexpr platform::Extent kExtent{.width = 192, .height = 128};
    const RendererFixture f;
    // Brighter towards the horizon, dark below it, and a sun of 2 x 2 texels that gives the
    // ground four times the light of the sky: 45 degrees up, behind the camera to the right.
    const auto radiance = [](int x, int y) {
        if ((x == 320 || x == 321) && (y == 64 || y == 65)) {
            return 8000.0F;
        }
        return y < kHeight / 2 ? 0.1F + (0.3F * static_cast<float>(y) / kHeight) : 0.05F;
    };
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::MeshId sphere = f.addMesh(makeSphere(48, 96));
    const renderer::MaterialId gray = f.addMaterial(
        {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
    const renderer::MaterialId clay = f.addMaterial(
        {.baseColorFactor = {0.7F, 0.45F, 0.3F, 1.0F}, .metallic = 0.0F, .roughness = 0.5F});
    const renderer::MaterialId metal = f.addMaterial(
        {.baseColorFactor = {0.9F, 0.8F, 0.6F, 1.0F}, .metallic = 1.0F, .roughness = 0.3F});
    const renderer::Placement ground = placeAt({0.0, 0.0, -10.0}, {40.0F, 40.0F, 1.0F},
                                               quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi));
    const renderer::Placement pillar = placeAt({-1.5, 1.0, -5.0}, {1.0F, 2.0F, 1.0F});
    const renderer::Placement left = placeAt({0.0, 0.6, -4.0}, {0.6F, 0.6F, 0.6F});
    const renderer::Placement right = placeAt({1.5, 0.6, -4.5}, {0.6F, 0.6F, 0.6F});
    const std::array instances{
        renderer::InstanceDesc{
            .mesh = quad, .material = gray, .current = ground, .previous = ground},
        renderer::InstanceDesc{
            .mesh = box, .material = gray, .current = pillar, .previous = pillar},
        renderer::InstanceDesc{.mesh = sphere, .material = clay, .current = left, .previous = left},
        renderer::InstanceDesc{
            .mesh = sphere, .material = metal, .current = right, .previous = right}};
    renderer::CameraDesc camera = cameraAt({0.0, 1.6, 0.0});
    camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.15F);
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = instances,
                              .environment = upload(f, 0.0F, radiance),
                              .accumulation = Accumulation::Converge};
    const renderer::FrameTarget target{.extent = kExtent, .readbacks = Readback::Display};
    const auto reference = displayBytes(f.render(frame, target, 4096));
    const auto flipOf = [&](std::uint32_t frames) {
        return meanFlip(reference, displayBytes(f.render(frame, target, frames)), kExtent.width,
                        kExtent.height);
    };
    // Without importance sampling a diffuse ray meets the sun once in about 15,000 samples.
    const auto converging = flipOf(512);
    MESSAGE("reference at 512 of 4096 frames: mean FLIP " << converging);
    CHECK(converging <= 0.02F);
    frame.accumulation = Accumulation::Temporal;
    const auto realtime = flipOf(64);
    MESSAGE("real-time: mean FLIP " << realtime);
    CHECK(realtime <= 0.042F); // 0.037
}

} // namespace kagami::test

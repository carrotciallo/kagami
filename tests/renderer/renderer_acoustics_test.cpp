// SPDX-License-Identifier: Apache-2.0
// Ray-traced acoustics (docs/audio.md §7): what walls, sheets and doors let through, the
// reverberation of a closed room against the statistical theory of room acoustics, and the reset.

#include "renderer_fixtures.hpp"

#include <kagami/shader_lib/passes.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::test {
namespace {

constexpr Vec3d kEar{0.0, 1.0, 0.0};
constexpr float kFrameSeconds = 1.0F / 60.0F;

/// Amplitude that wood passes (shaders/common/acoustic_materials.slang).
constexpr renderer::BandValues kWoodPasses{0.070F, 0.014F, 0.005F};

struct Listening {
    std::span<const renderer::InstanceDesc> instances;
    std::span<const renderer::AcousticSourceDesc> sources;
    int frames = 1;
    bool reset = false;
};

/// Renders frames heard from kEar.
void listen(const RendererFixture& f, const Listening& l) {
    const renderer::CameraDesc camera = cameraAt(kEar);
    for (int i = 0; i < l.frames; ++i) {
        unwrap(f.device->beginFrame(), "beginFrame");
        unwrap(f.renderer->renderFrame({.camera = camera,
                                        .previousCamera = camera,
                                        .instances = l.instances,
                                        .directLighting = false,
                                        .indirectLighting = false,
                                        .resetHistory = l.reset && i == 0,
                                        .deltaSeconds = kFrameSeconds,
                                        .acousticSources = l.sources},
                                       {.extent = {.width = 64, .height = 64}}),
               "renderFrame");
    }
}

/// Frames until the results of a change are back.
constexpr int kLatency = static_cast<int>(rhi::kFramesInFlight) + 1;

void checkGains(const renderer::AcousticSourceResult& result, const renderer::BandValues& gains) {
    for (std::size_t band = 0; band < gains.size(); ++band) {
        CAPTURE(band);
        CHECK(result.bandGains.at(band) == doctest::Approx(gains.at(band)).epsilon(0.01));
    }
}

} // namespace

TEST_CASE("acoustics: what stands between a source and the listener takes its share once") {
    const RendererFixture f;
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId wood = f.addMaterial({.acoustic = gpu::Acoustic::Wood});
    const renderer::MaterialId sheet =
        f.addMaterial({.doubleSided = true, .acoustic = gpu::Acoustic::Wood});
    const std::array source{renderer::AcousticSourceDesc{.key = 7, .position = {0.0, 1.0, -4.0}}};
    const auto between = [](double z, float depth) {
        return placeAt({0.0, 1.0, z}, {20.0F, 20.0F, depth});
    };
    const auto wall = [&](renderer::MeshId mesh, renderer::MaterialId material, double z) {
        const renderer::Placement place = between(z, 0.2F);
        return renderer::InstanceDesc{
            .mesh = mesh, .material = material, .entity = 3, .current = place, .previous = place};
    };
    const auto heard = [&](const std::vector<renderer::InstanceDesc>& instances,
                           const renderer::AcousticSourceDesc& from) {
        listen(f, {.instances = instances, .sources = {&from, 1}, .frames = kLatency});
        const renderer::Acoustics& acoustics = f.renderer->acoustics();
        REQUIRE(acoustics.sources.size() == 1);
        CHECK(acoustics.sources[0].key == from.key);
        return acoustics.sources[0];
    };
    const renderer::BandValues open{1.0F, 1.0F, 1.0F};

    // Beside the listener: no surface in between.
    checkGains(heard({wall(box, wood, 3.0)}, source[0]), open);
    checkGains(heard({wall(box, wood, -2.0)}, source[0]), kWoodPasses);
    checkGains(heard({wall(quad, sheet, -2.0)}, source[0]), kWoodPasses);
    checkGains(heard({wall(quad, wood, -2.0)}, source[0]), kWoodPasses);
    // Its back faces the listener.
    renderer::InstanceDesc turned = wall(quad, wood, -2.0);
    turned.current.rotation = turned.previous.rotation = {0.0F, 1.0F, 0.0F, 0.0F};
    checkGains(heard({turned}, source[0]), kWoodPasses);
    renderer::BandValues twice = kWoodPasses;
    std::ranges::transform(twice, twice.begin(), [](float gain) { return gain * gain; });
    checkGains(heard({wall(box, wood, -1.0), wall(box, wood, -2.0)}, source[0]), twice);

    renderer::AcousticSourceDesc own = source[0];
    own.entity = 3;
    checkGains(heard({wall(box, wood, -2.0)}, own), open);
    renderer::InstanceDesc proxy = wall(quad, wood, -2.0);
    proxy.lightProxy = true;
    checkGains(heard({proxy}, source[0]), open);
    // A wall close behind the source does not muffle it, though part of its sphere is beyond.
    checkGains(heard({wall(box, wood, -4.2)}, source[0]), open);
}

TEST_CASE("acoustics: a door that closes is heard within three frames") {
    const RendererFixture f;
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::MaterialId brick = f.addMaterial({.acoustic = gpu::Acoustic::Brick});
    const renderer::MaterialId wood = f.addMaterial({.acoustic = gpu::Acoustic::Wood});
    const auto part = [&](renderer::MaterialId material, const Vec3d& at, const Vec3& size) {
        const renderer::Placement place = placeAt(at, size);
        return renderer::InstanceDesc{
            .mesh = box, .material = material, .current = place, .previous = place};
    };
    // A wall with a doorway 1 m wide in front of the listener.
    std::vector<renderer::InstanceDesc> scene{
        part(brick, {-5.5, 1.5, -2.0}, {10.0F, 3.0F, 0.2F}),
        part(brick, {5.5, 1.5, -2.0}, {10.0F, 3.0F, 0.2F}),
        part(brick, {0.0, 2.6, -2.0}, {1.0F, 0.8F, 0.2F}),
        part(wood, {1.0, 1.1, -1.8}, {1.0F, 2.2F, 0.05F}),
    };
    const std::array source{renderer::AcousticSourceDesc{.position = {0.0, 1.0, -4.0}}};
    const auto gain = [&] { return f.renderer->acoustics().sources.at(0).bandGains; };

    listen(f, {.instances = scene, .sources = source, .frames = kLatency});
    CHECK(gain()[0] > 0.99F);
    scene.back().current.position.x = 0.0;
    listen(f, {.instances = scene, .sources = source, .frames = 3});
    checkGains({.bandGains = gain()}, kWoodPasses);
    scene.back().previous = scene.back().current;
    scene.back().current.position.x = 1.0;
    listen(f, {.instances = scene, .sources = source, .frames = 3});
    CHECK(gain()[0] > 0.99F);
}

TEST_CASE("acoustics: a closed room reverberates as the statistical theory says") {
    const RendererFixture f;
    const renderer::MeshId box = f.addMesh(makeBox());
    const renderer::MaterialId wood = f.addMaterial({.acoustic = gpu::Acoustic::Wood});
    constexpr Vec3 kRoom{8.0F, 4.0F, 6.0F};
    const renderer::Placement place = placeAt({1.0, 1.5, 1.0}, kRoom);
    const std::array room{
        renderer::InstanceDesc{.mesh = box, .material = wood, .current = place, .previous = place}};
    const std::array sources{
        renderer::AcousticSourceDesc{.key = 1, .position = {3.0, 2.0, 2.5}, .minDistance = 0.5F},
        // Four times the energy of the first, and quieter: it hardly shapes the reverb.
        renderer::AcousticSourceDesc{
            .key = 2, .position = {-1.0, 0.5, 3.0}, .gain = 0.01F, .minDistance = 1.0F},
    };
    listen(f, {.instances = room, .sources = sources, .frames = 60, .reset = true});
    const renderer::Acoustics& acoustics = f.renderer->acoustics();
    REQUIRE(acoustics.sources.size() == 2);
    REQUIRE(acoustics.reflections.has_value());
    const auto reflections =
        acoustics.reflections.value_or(std::array<renderer::BandValues, gpu::kAcousticBins>{});

    constexpr float kArea =
        2.0F * ((kRoom.x * kRoom.y) + (kRoom.y * kRoom.z) + (kRoom.z * kRoom.x));
    constexpr float kVolume = kRoom.x * kRoom.y * kRoom.z;
    constexpr std::array kAbsorption{0.11F, 0.07F, 0.06F};
    constexpr std::array kAir{0.0004F, 0.0034F, 0.0364F};
    constexpr float kFreePath = 4.0F * kVolume / kArea;
    float mean = 0.0F;
    for (std::size_t band = 0; band < 3; ++band) {
        CAPTURE(band);
        // Absorbed from one wall to the next, by the wall and by the air.
        const float kept = (1.0F - kAbsorption.at(band)) * std::exp(-kAir.at(band) * kFreePath);
        const float expected = 16.0F * kPi * 0.25F * kept / (kArea * (1.0F - kept));
        float energy = 0.0F;
        for (const renderer::BandValues& bin : reflections) {
            energy += bin.at(band);
        }
        MESSAGE("band ", band, ": energy ", energy, ", theory ", expected);
        CHECK(energy == doctest::Approx(expected).epsilon(0.25));
        mean += expected / 3.0F;

        // Decay between 50 and 250 ms (Norris and Eyring), in nepers per second.
        const auto window = [&](std::size_t first) {
            float sum = 0.0F;
            for (std::size_t i = first; i < first + 5; ++i) {
                sum += reflections.at(i).at(band);
            }
            return sum;
        };
        const float decay = std::log(window(5) / window(25)) / 0.2F;
        const float eyring = -std::log(kept) * 343.0F / kFreePath;
        MESSAGE("band ", band, ": decay ", decay, "/s, theory ", eyring);
        CHECK(decay == doctest::Approx(eyring).epsilon(0.25));
    }
    CHECK(acoustics.sources[0].reverbSend == doctest::Approx(std::sqrt(mean)).epsilon(0.15));
    CHECK(acoustics.sources[1].reverbSend ==
          doctest::Approx(2.0F * acoustics.sources[0].reverbSend).epsilon(0.15));

    // Nothing of the room stays after a reset, and the open air returns nothing.
    listen(f, {.sources = sources, .reset = true});
    CHECK(acoustics.sources.empty());
    CHECK_FALSE(acoustics.reflections.has_value());
    listen(f, {.sources = sources, .frames = kLatency - 1});
    REQUIRE(acoustics.sources.size() == 2);
    CHECK(acoustics.sources[0].reverbSend == 0.0F);
    CHECK(acoustics.sources[0].bandGains[2] == 1.0F);
}

} // namespace kagami::test

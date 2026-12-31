// SPDX-License-Identifier: Apache-2.0
// Pass coverage for the GPU-assisted validation run. GPU-AV only checks shader accesses that
// actually execute, and the image-quality gates run under synchronization validation only
// (AGENTS.md §4.3), so this gpu-smoke case drives every renderer pass at a small extent: all
// accumulation modes, every light type including IES profiles and gobos, the atmosphere, textured
// and transmissive materials, a lighting change, motion, HDR10, the test pattern and picking.
#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::Readback;

/// Every pass the renderer records. A new pass belongs here and in the frame sequence below.
constexpr auto kPasses = std::to_array<std::string_view>({"upload",
                                                          "publish_uploads",
                                                          "texture_feedback_clear",
                                                          "texture_feedback_readback",
                                                          "build_blas",
                                                          "upload_instances",
                                                          "build_tlas",
                                                          "bsdf_luts",
                                                          "sky_transmittance",
                                                          "sky_multiple_scattering",
                                                          "sky_view",
                                                          "sky_importance",
                                                          "aerial_perspective",
                                                          "visbuffer",
                                                          "meshlet_cull",
                                                          "resolve",
                                                          "di_presample",
                                                          "di_candidates",
                                                          "di_reuse",
                                                          "gi_trace",
                                                          "gi_upsample",
                                                          "cache_clear",
                                                          "cache_update",
                                                          "cache_resolve",
                                                          "spec_trace",
                                                          "subsurface",
                                                          "toon_visibility",
                                                          "toon_temporal",
                                                          "toon_shade",
                                                          "fog_tiles",
                                                          "fog_inject",
                                                          "fog_integrate",
                                                          "translucent_prepass",
                                                          "translucent_resolve",
                                                          "translucent_temporal",
                                                          "translucent_spatial",
                                                          "translucent_energy_clear",
                                                          "translucent_gain",
                                                          "translucent",
                                                          "translucent_composite",
                                                          "lighting_inputs",
                                                          "lighting_inputs_glass",
                                                          "resolve_lit",
                                                          "dn_spread",
                                                          "specular_gather",
                                                          "glass_gather",
                                                          "translucent_upsample",
                                                          "dn_temporal",
                                                          "dn_atrous",
                                                          "dn_atrous_wide",
                                                          "dn_compose",
                                                          "accumulate",
                                                          "spatial",
                                                          "reference_pt",
                                                          "taau",
                                                          "fsr3_clear",
                                                          "fsr3_inputs",
                                                          "fsr3_luma_pyramid",
                                                          "fsr3_shading_pyramid",
                                                          "fsr3_shading",
                                                          "fsr3_reactivity",
                                                          "fsr3_instability",
                                                          "fsr3_accumulate",
                                                          "bloom_down",
                                                          "bloom_up",
                                                          "bloom_composite",
                                                          "flare",
                                                          "glare_streak",
                                                          "glare_composite",
                                                          "dof_prepare",
                                                          "dof_tiles",
                                                          "dof_gather",
                                                          "dof_composite",
                                                          "motion_prepare",
                                                          "motion_tiles",
                                                          "motion_blur",
                                                          "motion_resolve",
                                                          "drt",
                                                          "encode",
                                                          "pick"});

/// A `size` x `size` RGBA8 image whose texels come from `texel(x, y)`.
[[nodiscard]] renderer::ImageId uploadRgba8(const RendererFixture& f, std::uint32_t size,
                                            rhi::Format format, const auto& texel) {
    std::vector<std::byte> rgba;
    for (std::uint32_t y = 0; y < size; ++y) {
        for (std::uint32_t x = 0; x < size; ++x) {
            for (const std::uint8_t v : texel(x, y)) {
                rgba.push_back(std::byte{v});
            }
        }
    }
    const std::vector<std::vector<std::byte>> mips{rgba};
    return value(
        f.renderer->addImage({.width = size, .height = size, .format = format, .mips = mips}),
        "addImage");
}

/// A flat light profile: R16F 1.0 (0x3C00) in every texel.
[[nodiscard]] renderer::ImageId uploadFlatProfile(const RendererFixture& f) {
    constexpr std::uint32_t kWidth = 64;
    constexpr std::uint32_t kHeight = 128;
    std::vector<std::byte> texels;
    for (std::uint32_t i = 0; i < kWidth * kHeight; ++i) {
        texels.insert(texels.end(), {std::byte{0x00}, std::byte{0x3C}});
    }
    const std::vector<std::vector<std::byte>> mips{texels};
    return value(
        f.renderer->addImage(
            {.width = kWidth, .height = kHeight, .format = rhi::Format::R16Float, .mips = mips}),
        "addImage");
}

} // namespace

TEST_CASE("every renderer pass runs: lights, atmosphere, all accumulation modes and outputs" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const auto quad = f.addMesh(makeQuad());
    const auto sphere = f.addMesh(makeSphere(12, 24));
    const auto checker =
        uploadRgba8(f, 4, rhi::Format::Rgba8Srgb, [](std::uint32_t x, std::uint32_t y) {
            const auto v = static_cast<std::uint8_t>(((x ^ y) & 1U) != 0U ? 220 : 40);
            return std::array<std::uint8_t, 4>{v, v, v, 255};
        });
    const auto bumps =
        uploadRgba8(f, 4, rhi::Format::Rgba8Unorm, [](std::uint32_t x, std::uint32_t) {
            return std::array<std::uint8_t, 4>{static_cast<std::uint8_t>(x * 60), 128, 255, 255};
        });
    // Streamed (docs/geometry.md §6.3): the texture feedback passes run while one exists.
    std::vector<std::vector<std::byte>> tail;
    for (std::uint32_t size = 128; size > 0; size /= 2) {
        tail.emplace_back(std::size_t{size} * size * 4, std::byte{0xFF});
    }
    const auto streamed = value(f.renderer->addImage({.width = 256,
                                                      .height = 256,
                                                      .format = rhi::Format::Rgba8Unorm,
                                                      .mips = tail,
                                                      .mipLevels = 9}),
                                "addImage");
    const auto ground = f.addMaterial({.metallic = 0.0F,
                                       .roughness = 0.6F,
                                       .baseColor = checker,
                                       .normal = bumps,
                                       .metalRough = streamed});
    const auto mirror = f.addMaterial({.roughness = 0.0F});
    // Subsurface too, so the real-time subsurface pass runs.
    const auto glossy = f.addMaterial({.baseColorFactor = {0.1F, 0.1F, 0.1F, 1.0F},
                                       .metallic = 0.0F,
                                       .roughness = 0.2F,
                                       .subsurfaceRadius = {0.02F, 0.01F, 0.005F}});
    const auto glass = f.addMaterial({.metallic = 0.0F, .roughness = 0.1F, .transmission = 1.0F});
    const auto emitter = f.addMaterial(
        {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = {50.0F, 40.0F, 30.0F}});

    const auto down = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * std::numbers::pi_v<float>);
    const auto floor = placeAt({0.0, -0.5, -2.0}, {4.0F, 4.0F, 1.0F}, down);
    const auto lamp = placeAt({0.8, 0.6, -2.5}, {0.3F, 0.3F, 1.0F});
    const auto ball = placeAt({-0.5, 0.0, -2.0}, {0.3F, 0.3F, 0.3F});
    const auto ballMoved = placeAt({-0.4, 0.0, -2.0}, {0.3F, 0.3F, 0.3F});
    const auto mirrorBall = placeAt({0.4, 0.0, -2.2}, {0.3F, 0.3F, 0.3F});
    const auto glassBall = placeAt({0.0, 0.1, -1.6}, {0.2F, 0.2F, 0.2F});
    const auto instancesAt = [&](const renderer::Placement& current,
                                 const renderer::Placement& previous) {
        return std::array{
            renderer::InstanceDesc{
                .mesh = quad, .material = ground, .entity = 1, .current = floor, .previous = floor},
            renderer::InstanceDesc{
                .mesh = quad, .material = emitter, .entity = 2, .current = lamp, .previous = lamp},
            renderer::InstanceDesc{.mesh = sphere,
                                   .material = glossy,
                                   .entity = 3,
                                   .current = current,
                                   .previous = previous},
            renderer::InstanceDesc{.mesh = sphere,
                                   .material = mirror,
                                   .entity = 4,
                                   .current = mirrorBall,
                                   .previous = mirrorBall},
            renderer::InstanceDesc{.mesh = sphere,
                                   .material = glass,
                                   .entity = 5,
                                   .current = glassBall,
                                   .previous = glassBall}};
    };
    const auto still = instancesAt(ball, ball);
    const auto moving = instancesAt(ballMoved, ball);

    const auto gobo = uploadRgba8(f, 2, rhi::Format::Rgba8Srgb, [](std::uint32_t x, std::uint32_t) {
        return std::array<std::uint8_t, 4>{255, static_cast<std::uint8_t>(x * 255), 0, 255};
    });
    const auto spotDown = placeAt({0.0, 1.0, -2.0}, {1.0F, 1.0F, 1.0F}, down);
    std::array lights{
        renderer::LightDesc{.type = renderer::LightType::Directional,
                            .placement = placeAt({}, {1.0F, 1.0F, 1.0F},
                                                 quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.8F)),
                            .intensity = 20000.0F,
                            .angularRadius = 0.004654F,
                            .sun = true},
        renderer::LightDesc{.type = renderer::LightType::Spot,
                            .placement = spotDown,
                            .intensity = 200.0F,
                            .outerConeAngle = 0.8F,
                            .radius = 0.05F,
                            .profile = uploadFlatProfile(f),
                            .profileSolidAngle = 4.0F * std::numbers::pi_v<float>,
                            .gobo = gobo},
        renderer::LightDesc{.type = renderer::LightType::Rect,
                            .placement = placeAt({-1.0, 0.8, -2.0}, {1.0F, 1.0F, 1.0F}, down),
                            .intensity = 500.0F,
                            .size = {0.4F, 0.4F}}};

    // Particles (docs/rendering.md §9.3): a textured card and a soft disk, both in front of the
    // glass ball, so the particle draw lands between translucent instances.
    const std::array particles{
        renderer::ParticleDesc{.position = {0.1, 0.1, -1.4}, .size = 0.2F, .texture = checker},
        renderer::ParticleDesc{.position = {-0.1, 0.1, -1.9},
                               .size = 0.2F,
                               .rotation = 0.5F,
                               .color = {0.8F, 0.5F, 0.2F, 0.7F},
                               .emission = {2.0F, 1.0F, 0.5F}}};
    const auto camera = cameraAt({0.0, 0.2, 0.0});
    renderer::FrameDesc frame{.camera = camera,
                              .previousCamera = camera,
                              .instances = still,
                              .lights = lights,
                              .particles = particles,
                              .environment = {.mode = renderer::EnvironmentMode::Atmosphere}};
    renderer::FrameTarget target{.extent = {48, 32}};

    std::set<std::string, std::less<>> seen;
    std::uint32_t index = 0;
    const auto renderOne = [&](Readback readbacks) {
        unwrap(f.device->beginFrame(), "beginFrame");
        for (const rg::PassTiming& pass : f.renderer->stats().passes) {
            seen.emplace(pass.name);
        }
        frame.frameIndex = index;
        frame.resetHistory = index == 0;
        ++index;
        target.readbacks = readbacks;
        unwrap(f.renderer->renderFrame(frame, target), "renderFrame");
        return readbacks == Readback::None ? renderer::FrameReadback{}
                                           : value(f.renderer->readback(), "readback");
    };

    // Real-time path: ReSTIR DI/GI, radiance cache, specular trace and the denoiser.
    for (int i = 0; i < 3; ++i) {
        (void)renderOne(Readback::None);
    }
    const auto lit = renderOne(Readback::Radiance | Readback::Display | Readback::Motion |
                               Readback::Visibility | Readback::Depth | Readback::Pick);
    CHECK(lit.radiance.size() == std::size_t{48} * 32 * 4);
    CHECK(lit.pick.has_value());

    // The denoiser dump (docs/rfc/0005-neural-denoising.md §4.2), next to a VisBuffer readback
    // of the same frame.
    const auto dumped = renderOne(Readback::Denoiser | Readback::Visibility);
    const renderer::DenoiserReadback& dn = dumped.denoiser;
    constexpr std::size_t kPixels = std::size_t{48} * 32;
    for (const auto* half : {&dn.diffuse, &dn.specular, &dn.diffuseAlbedo, &dn.specularAlbedo,
                             &dn.emission, &dn.normal, &dn.temporalDiffuse, &dn.temporalSpecular,
                             &dn.fast, &dn.filteredDiffuse, &dn.filteredSpecular}) {
        CHECK(half->size() == kPixels * 4);
    }
    CHECK(dn.position.size() == kPixels * 4);
    CHECK(dn.motion.size() == kPixels * 2);
    CHECK(dn.visibility == dumped.visibility);
    target.readbacks = Readback::Accumulated; // Mean and Converge frames only.
    CHECK_FALSE(f.renderer->renderFrame(frame, target).has_value());

    // A light change (cache clear) and an object moving (motion, disocclusion).
    lights[2].intensity = 900.0F;
    frame.instances = moving;
    (void)renderOne(Readback::Motion);
    frame.instances = still;

    // Uniform environment, Mean (accumulate, spatial), Converge (reference_pt).
    frame.environment = {.mode = renderer::EnvironmentMode::Uniform,
                         .radiance = {0.5F, 0.5F, 0.5F}};
    frame.accumulation = Accumulation::Mean;
    (void)renderOne(Readback::None);
    (void)renderOne(Readback::None);
    frame.accumulation = Accumulation::Converge;
    (void)renderOne(Readback::None);
    (void)renderOne(Readback::Radiance);

    // HDR10 encode, the HDR10 test pattern and the instance-id debug view.
    frame.accumulation = Accumulation::Temporal;
    target.encoding = rhi::DisplayEncoding::Hdr10;
    (void)renderOne(Readback::Display);
    target.testPattern = true;
    (void)renderOne(Readback::Display);
    target.testPattern = false;
    frame.view = renderer::DebugView::InstanceIds;
    (void)renderOne(Readback::Display);
    frame.view = renderer::DebugView::Lit;

    // TAAU at half resolution (24x16 internal), with a pick through the upscaled frame; bloom
    // over the native output, then over the internal radiance of a frame without TAAU.
    frame.upscaling = renderer::Taau{.renderScale = 0.5F};
    (void)renderOne(Readback::None);
    target.readbacks = Readback::Denoiser; // Needs the internal extent to equal the output's.
    CHECK_FALSE(f.renderer->renderFrame(frame, target).has_value());
    frame.bloom = 0.04F;
    const auto upscaled = renderOne(Readback::Radiance | Readback::Display | Readback::Pick);
    CHECK(upscaled.radiance.size() == std::size_t{48} * 32 * 4);
    CHECK(upscaled.pick.has_value());
    frame.upscaling = renderer::Taau{.renderScale = 0.5F, .upscaler = renderer::Upscaler::Fsr3};
    CHECK(renderOne(Readback::Radiance).radiance.size() == std::size_t{48} * 32 * 4);
    frame.upscaling = renderer::NoUpscale{};
    (void)renderOne(Readback::Display);
    frame.bloom = 0.0F;
    frame.flare = 0.1F; // Flare alone: only bloom levels 0 and 1.
    (void)renderOne(Readback::Display);
    frame.bloom = 0.04F; // Both.
    (void)renderOne(Readback::Display);
    frame.bloom = 0.0F;
    frame.flare = 0.0F;
    frame.glare = 0.05F; // Glare alone, five blades: five spike lines.
    frame.camera.bladeCount = 5;
    (void)renderOne(Readback::Display);
    frame.bloom = 0.04F; // With bloom and flare.
    frame.flare = 0.1F;
    (void)renderOne(Readback::Display);
    frame.bloom = 0.0F;
    frame.flare = 0.0F;
    frame.glare = 0.0F;
    frame.camera.bladeCount = 0;
    // Depth of field over the native output, with a tilted focus plane.
    frame.camera.fNumber = 2.0F;
    frame.camera.tiltShift = {0.1F, -0.1F};
    (void)renderOne(Readback::Display);
    frame.camera.fNumber = 0.0F;
    frame.camera.tiltShift = {0.0F, 0.0F};
    // Motion blur under a moving instance, after TAAU and without it.
    frame.camera.shutterAngle = 3.0F;
    frame.instances = moving;
    (void)renderOne(Readback::Display);
    frame.upscaling = renderer::Taau{.renderScale = 0.5F};
    (void)renderOne(Readback::Display);
    frame.upscaling = renderer::NoUpscale{};
    frame.instances = still;
    frame.camera.shutterAngle = 0.0F;

    // Sparse GI rates (gi_upsample): the glass ball runs the sparse glass gi_trace, and Quarter
    // also runs through TAAU.
    frame.giRate = renderer::GiRate::Checkerboard;
    (void)renderOne(Readback::None);
    (void)renderOne(Readback::Radiance);
    frame.giRate = renderer::GiRate::Quarter;
    (void)renderOne(Readback::None);
    frame.instances = moving;
    (void)renderOne(Readback::Motion);
    frame.instances = still;
    frame.accumulation = Accumulation::Mean;
    (void)renderOne(Readback::None);
    frame.accumulation = Accumulation::Temporal;
    frame.upscaling = renderer::Taau{.renderScale = 0.5F};
    (void)renderOne(Readback::None);
    target.readbacks = Readback::Denoiser; // Needs the internal extent to equal the output's.
    CHECK_FALSE(f.renderer->renderFrame(frame, target).has_value());
    (void)renderOne(Readback::Radiance);
    frame.upscaling = renderer::NoUpscale{};
    frame.giRate = renderer::GiRate::Full;

    // Froxel fog under the atmosphere: the history frame after a reset, a sparse rate, Mean, and
    // Converge (reference_pt traces the fog, no froxel passes).
    frame.environment = {.mode = renderer::EnvironmentMode::Atmosphere};
    frame.fog = {.density = 0.05F, .heightFalloff = 0.2F, .albedo = {0.8F, 0.8F, 0.8F}, .g = 0.3F};
    (void)renderOne(Readback::None);
    (void)renderOne(Readback::Radiance);
    // Local fog volumes next to it.
    const std::array fogVolumes{
        renderer::FogVolumeDesc{.placement = placeAt({0.0, 0.0, -2.0}, {2.0F, 1.0F, 2.0F}),
                                .medium = {.density = 0.5F, .heightFalloff = 0.3F}},
        renderer::FogVolumeDesc{.placement = placeAt({0.5, 0.0, -2.0}, {2.0F, 1.0F, 2.0F}),
                                .shape = renderer::FogVolumeShape::Ellipsoid,
                                .medium = {.density = 0.5F, .g = 0.5F}}};
    frame.fogVolumes = fogVolumes;
    (void)renderOne(Readback::Radiance);
    frame.giRate = renderer::GiRate::Checkerboard;
    (void)renderOne(Readback::Radiance);
    frame.giRate = renderer::GiRate::Full;
    frame.accumulation = Accumulation::Mean;
    (void)renderOne(Readback::None);
    frame.accumulation = Accumulation::Converge;
    // The accumulated readback precedes aerial perspective and fog.
    const auto converged = renderOne(Readback::Radiance | Readback::Accumulated);
    CHECK(converged.accumulated.size() == converged.radiance.size());
    CHECK(converged.accumulated != converged.radiance);
    frame.accumulation = Accumulation::Temporal;
    frame.fog = {};
    frame.fogVolumes = {};

    // The key light of toon surfaces (§4.6), every shading model with its textures: a ball, the
    // first frame and one with history, then Mean.
    const auto toon = [&](const renderer::ToonModel& model) {
        return f.addMaterial({.metallic = 0.0F,
                              .doubleSided = true,
                              .toon = renderer::ToonDesc{.model = model,
                                                         .shadeColor = {0.3F, 0.2F, 0.2F},
                                                         .shadingShiftTextureScale = 0.1F,
                                                         .rimColor = {0.2F, 0.2F, 0.2F},
                                                         .shadeMultiply = checker,
                                                         .shadingShiftImage = bumps,
                                                         .rimMultiply = checker,
                                                         .shadowMask = streamed}});
    };
    auto stylized = still;
    frame.instances = stylized;
    lights[0].toonKey = true;
    for (const renderer::ToonModel& model :
         {renderer::ToonModel{renderer::ToonGeneric{}},
          renderer::ToonModel{renderer::ToonFace{.sdf = checker}},
          renderer::ToonModel{renderer::ToonHair{.shiftImage = streamed}}}) {
        stylized[2].material = toon(model);
        (void)renderOne(Readback::None);
        (void)renderOne(Readback::Radiance);
        frame.accumulation = Accumulation::Mean;
        (void)renderOne(Readback::Radiance);
        frame.accumulation = Accumulation::Temporal;
    }
    // The lighting grid (§6.4) with the glass of `still`: the first frame and one with history.
    frame.instances = still;
    frame.upscaling = renderer::Taau{.renderScale = 1.0F};
    frame.lightingDivisor = 2;
    (void)renderOne(Readback::None);
    (void)renderOne(Readback::Radiance);
    frame.lightingDivisor = 1;
    // The upscalers of vendors, on an extent they accept.
    target.extent = {.width = 320, .height = 180};
    for (const auto upscaler :
         {renderer::Upscaler::Dlss, renderer::Upscaler::DlssRr, renderer::Upscaler::Fsr4,
          renderer::Upscaler::Xess, renderer::Upscaler::Oidn}) {
        if (f.renderer->upscalerAvailable(upscaler)) {
            frame.upscaling = renderer::Taau{.renderScale = 0.5F, .upscaler = upscaler};
            (void)renderOne(Readback::None);
            CHECK(renderOne(Readback::Radiance).radiance.size() == std::size_t{320} * 180 * 4);
        }
    }

    // Pass timings lag kFramesInFlight frames: flush them.
    for (std::uint32_t i = 0; i < rhi::kFramesInFlight + 1; ++i) {
        (void)renderOne(Readback::None);
    }
    for (const std::string_view pass : kPasses) {
        CAPTURE(pass);
        CHECK(seen.contains(pass));
    }
}

} // namespace kagami::test

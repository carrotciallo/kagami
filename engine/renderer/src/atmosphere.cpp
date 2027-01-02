// SPDX-License-Identifier: Apache-2.0
// Physical sky, CPU side (docs/rendering.md §4.4): the LUT resources, the sun's transmittance
// towards the camera, the frame's SkyRecord and the LUT passes of shaders/sky.slang.
//
// Dirty triggers: transmittance and multiple scattering are written once (the Earth atmosphere
// has no parameters yet); the sky view and its importance map whenever the sun changes or the
// camera altitude moves by more than 10 m; the aerial-perspective froxels every atmosphere frame.
//
// Also the frame constants of the other environments: a uniform radiance or a map.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>

namespace kagami::renderer {
namespace {

// Hillaire 2020 Earth defaults per km, mirrored from shaders/common/atmosphere.slang.
constexpr double kGroundRadius = 6360.0;
constexpr double kTopRadius = 6460.0;
constexpr std::array<double, 3> kRayleighScattering{5.802e-3, 13.558e-3, 33.1e-3};
constexpr double kRayleighScaleHeight = 8.0;
constexpr double kMieExtinction = 4.440e-3;
constexpr double kMieScaleHeight = 1.2;
constexpr std::array<double, 3> kOzoneAbsorption{0.650e-3, 1.881e-3, 0.085e-3};
constexpr double kOzoneCenter = 25.0;
constexpr double kOzoneHalfWidth = 15.0;
constexpr std::uint32_t kTransmittanceSteps = 256;

/// Aerial-perspective depth (Hillaire 2020: 32 km).
constexpr float kAerialDistance = 32.0F;
/// The sky view is rebuilt when the camera altitude moves by more than this (km).
constexpr float kSkyViewAltitudeStep = 0.01F;
/// Lowest camera altitude the atmosphere sees (km), so horizontal rays stay above the ground.
constexpr double kMinAltitude = 1e-3;

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kSampled{.access = rg::Access::SampledRead, .stages = kCompute};
constexpr rg::ResourceState kStorageRead{.access = rg::Access::StorageRead, .stages = kCompute};

// Linear Rec.2020 <-> Rec.709 (common/color.slang); the atmosphere acts per Rec.709 channel.
constexpr std::array<std::array<double, 3>, 3> kRec2020ToRec709{{
    {1.6604910023, -0.5876411389, -0.0728498633},
    {-0.1245504746, 1.1328998971, -0.0083494226},
    {-0.0181507634, -0.1005788980, 1.1187296614},
}};
constexpr std::array<std::array<double, 3>, 3> kRec709ToRec2020{{
    {0.6274038959, 0.3292830384, 0.0433130657},
    {0.0690972894, 0.9195403951, 0.0113623156},
    {0.0163914389, 0.0880133079, 0.8955952532},
}};

[[nodiscard]] std::array<double, 3> multiply(const std::array<std::array<double, 3>, 3>& m,
                                             const std::array<double, 3>& v) {
    return {(m[0][0] * v[0]) + (m[0][1] * v[1]) + (m[0][2] * v[2]),
            (m[1][0] * v[0]) + (m[1][1] * v[1]) + (m[1][2] * v[2]),
            (m[2][0] * v[0]) + (m[2][1] * v[1]) + (m[2][2] * v[2])};
}

/// Rec.709 transmittance from radius `r` (km) along a direction at cos `mu` from the zenith to
/// the top of the atmosphere; 0 when the ground is in the way.
[[nodiscard]] std::array<double, 3> transmittanceToTop(double r, double mu) {
    const double groundDisc = (r * r * ((mu * mu) - 1.0)) + (kGroundRadius * kGroundRadius);
    if (mu < 0.0 && groundDisc >= 0.0) {
        return {0.0, 0.0, 0.0};
    }
    const double topDisc = (r * r * ((mu * mu) - 1.0)) + (kTopRadius * kTopRadius);
    const double length = (-r * mu) + std::sqrt(std::max(topDisc, 0.0));
    const double dt = length / kTransmittanceSteps;
    std::array<double, 3> depth{};
    for (std::uint32_t i = 0; i < kTransmittanceSteps; ++i) {
        const double t = (i + 0.5) * dt;
        const double h = std::sqrt((r * r) + (t * t) + (2.0 * r * t * mu)) - kGroundRadius;
        const double rayleigh = std::exp(-h / kRayleighScaleHeight);
        const double mie = std::exp(-h / kMieScaleHeight);
        const double ozone = std::max(1.0 - (std::abs(h - kOzoneCenter) / kOzoneHalfWidth), 0.0);
        for (std::size_t c = 0; c < 3; ++c) {
            depth[c] += ((kRayleighScattering[c] * rayleigh) + (kMieExtinction * mie) +
                         (kOzoneAbsorption[c] * ozone)) *
                        dt;
        }
    }
    return {std::exp(-depth[0]), std::exp(-depth[1]), std::exp(-depth[2])};
}

[[nodiscard]] Result<rhi::TextureHandle> createLut(rhi::Device& device, std::uint32_t width,
                                                   std::uint32_t height, std::uint32_t depth,
                                                   std::string_view name) {
    return device.createTexture(
        rhi::TextureDesc{.width = width,
                         .height = height,
                         .depth = depth,
                         .format = rhi::Format::Rgba16Float,
                         .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Storage,
                         .debugName = name,
                         .concurrent = true});
}

} // namespace

Result<void> Renderer::Impl::writeEnvironment(const EnvironmentDesc& environment,
                                              gpu::FrameConstants& constants) const {
    if (environment.mode != EnvironmentMode::Map) {
        const auto& radiance = environment.radiance;
        constants.environment = {radiance[0], radiance[1], radiance[2]};
        return {};
    }
    const ImageResource* map = images.get(environment.map);
    const ImageResource* table = images.get(environment.table);
    const bool scaled = std::isfinite(environment.scale) && environment.scale > 0.0F;
    if (map == nullptr || table == nullptr || table->width != gpu::kEnvironmentTableWidth ||
        table->height != gpu::kEnvironmentTableHeight || !scaled ||
        !std::isfinite(environment.rotation)) {
        return makeError(ErrorCode::InvalidArgument,
                         "an environment map needs a known image, its sampling table, a positive "
                         "scale and a finite rotation");
    }
    constants.environment = {environment.scale, environment.scale, environment.scale};
    constants.environmentMap = map->sampled;
    constants.environmentTable = table->sampled;
    constants.environmentRotation = environment.rotation;
    return {};
}

Result<void> Renderer::Impl::ensureAtmosphere() {
    AtmosphereResources& a = atmosphere;
    if (a.importance.isValid()) {
        return {};
    }
    struct Lut {
        rhi::TextureHandle* out;
        std::array<std::uint32_t, 3> size;
        std::string_view name;
    };
    const std::array luts{
        Lut{&a.transmittance,
            {gpu::kSkyTransmittanceWidth, gpu::kSkyTransmittanceHeight, 1},
            "sky_transmittance"},
        Lut{&a.multiScattering,
            {gpu::kSkyMultiScatteringSize, gpu::kSkyMultiScatteringSize, 1},
            "sky_multiple_scattering"},
        Lut{&a.skyView, {gpu::kSkyViewWidth, gpu::kSkyViewHeight, 1}, "sky_view"},
        Lut{&a.aerialScattering,
            {gpu::kAerialPerspectiveSize, gpu::kAerialPerspectiveSize, gpu::kAerialPerspectiveSize},
            "aerial_scattering"},
        Lut{&a.aerialTransmittance,
            {gpu::kAerialPerspectiveSize, gpu::kAerialPerspectiveSize, gpu::kAerialPerspectiveSize},
            "aerial_transmittance"},
    };
    // All or nothing (#96 A13): a retry after a failure must not overwrite live handles.
    const auto rollBack = [&](const Error& error) -> Result<void> {
        for (const Lut& lut : luts) {
            device->destroyTexture(*lut.out);
            *lut.out = {};
        }
        return std::unexpected(error);
    };
    for (const Lut& lut : luts) {
        auto texture = createLut(*device, lut.size[0], lut.size[1], lut.size[2], lut.name);
        if (!texture) {
            return rollBack(texture.error());
        }
        *lut.out = *texture;
    }
    auto importance = device->createBuffer(
        rhi::BufferDesc{.size = std::uint64_t{gpu::kSkyImportanceFloats} * sizeof(float),
                        .usage = rhi::BufferUsage::Storage,
                        .location = rhi::MemoryLocation::Device,
                        .category = rhi::MemoryCategory::Textures,
                        .debugName = "sky_importance",
                        .concurrent = true});
    if (!importance) {
        return rollBack(importance.error());
    }
    a.importance = *importance;
    return {};
}

void Renderer::Impl::destroyAtmosphere() const {
    const AtmosphereResources& a = atmosphere;
    for (const rhi::TextureHandle t : {a.transmittance, a.multiScattering, a.skyView,
                                       a.aerialScattering, a.aerialTransmittance}) {
        device->destroyTexture(t);
    }
    device->destroyBuffer(a.importance);
}

double Renderer::Impl::atmosphereViewRadius(const CameraDesc& camera) {
    return kGroundRadius + std::max(camera.position.y * 1e-3, kMinAltitude);
}

void Renderer::Impl::attenuateSun(gpu::LightRecord& sun, double viewRadius) {
    // The record points from the sun; mu is the sun's cos zenith angle.
    const std::array<double, 3> t = transmittanceToTop(viewRadius, -sun.direction.y);
    const std::array<double, 3> color709 =
        multiply(kRec2020ToRec709, {sun.color.x, sun.color.y, sun.color.z});
    const std::array<double, 3> color =
        multiply(kRec709ToRec2020, {color709[0] * t[0], color709[1] * t[1], color709[2] * t[2]});
    sun.color = {static_cast<float>(color[0]), static_cast<float>(color[1]),
                 static_cast<float>(color[2])};
}

Result<gpu::SkyRecord> Renderer::Impl::prepareSky(bool enabled,
                                                  const std::optional<gpu::LightRecord>& sun,
                                                  double viewRadius) {
    AtmosphereResources& a = atmosphere;
    a.active = enabled;
    if (!enabled) {
        return gpu::SkyRecord{};
    }
    if (auto r = ensureAtmosphere(); !r) {
        return std::unexpected(r.error());
    }
    gpu::Float3 direction{0.0F, 1.0F, 0.0F};
    gpu::Float3 illuminance{0.0F, 0.0F, 0.0F};
    if (sun) {
        direction = {-sun->direction.x, -sun->direction.y, -sun->direction.z};
        const std::array<double, 3> e =
            multiply(kRec2020ToRec709,
                     {sun->color.x * double{sun->intensity}, sun->color.y * double{sun->intensity},
                      sun->color.z * double{sun->intensity}});
        illuminance = {static_cast<float>(e[0]), static_cast<float>(e[1]),
                       static_cast<float>(e[2])};
    }
    const auto radius = static_cast<float>(viewRadius);
    const AtmosphereResources::Inputs& w = a.written;
    const bool sameSun = direction.x == w.sunDirection.x && direction.y == w.sunDirection.y &&
                         direction.z == w.sunDirection.z && illuminance.x == w.sunIlluminance.x &&
                         illuminance.y == w.sunIlluminance.y && illuminance.z == w.sunIlluminance.z;
    a.skyViewDirty =
        !a.skyViewWritten || !sameSun || std::abs(radius - w.viewRadius) > kSkyViewAltitudeStep;
    a.frame = a.skyViewDirty ? AtmosphereResources::Inputs{.sunDirection = direction,
                                                           .sunIlluminance = illuminance,
                                                           .viewRadius = radius}
                             : w;
    return gpu::SkyRecord{.importance = device->bufferAddress(a.importance),
                          .sunDirection = a.frame.sunDirection,
                          .viewRadius = a.frame.viewRadius,
                          .sunIlluminance = a.frame.sunIlluminance,
                          .aerialDistance = kAerialDistance,
                          .transmittanceLut = device->sampledIndex(a.transmittance),
                          .multiScatteringLut = device->sampledIndex(a.multiScattering),
                          .skyViewLut = device->sampledIndex(a.skyView),
                          .aerialScattering = device->sampledIndex(a.aerialScattering),
                          .aerialTransmittance = device->sampledIndex(a.aerialTransmittance),
                          .sampler = device->samplerIndex(clampSampler)};
}

void Renderer::Impl::declareSky() {
    const AtmosphereResources& a = atmosphere;
    if (!a.active) {
        return;
    }
    const auto import = [this](rhi::TextureHandle t, bool written, std::string_view name) {
        return graph.importTexture(
            t, rg::ImportDesc{.state = written ? kSampled : rg::ResourceState{}, .name = name});
    };
    ids.skyTransmittance = import(a.transmittance, a.lutsWritten, "sky_transmittance");
    ids.skyMultiScattering = import(a.multiScattering, a.lutsWritten, "sky_multiple_scattering");
    ids.skyView = import(a.skyView, a.skyViewWritten, "sky_view");
    ids.aerialScattering = import(a.aerialScattering, a.aerialWritten, "aerial_scattering");
    ids.aerialTransmittance =
        import(a.aerialTransmittance, a.aerialWritten, "aerial_transmittance");
    ids.skyImportance = graph.importBuffer(
        a.importance, rg::ImportDesc{.state = a.skyViewWritten ? kStorageRead : rg::ResourceState{},
                                     .name = "sky_importance"});

    // One compute pass of shaders/sky.slang writing `target` (and `target2`).
    const auto lutPass = [this](std::string_view name, rhi::PipelineHandle pipeline,
                                rg::TextureId* target, rg::TextureId* target2,
                                std::array<std::uint32_t, 2> dispatch) {
        auto pass =
            graph.addPass(name, rhi::QueueType::Graphics,
                          [this, pipeline, target, target2, dispatch](rg::PassContext& c) {
                              c.commands().bindPipeline(pipeline);
                              c.commands().pushConstants(gpu::SkyParams{
                                  .frame = frameAddress,
                                  .target = target != nullptr ? storageSlot(c, *target) : 0,
                                  .target2 = target2 != nullptr ? storageSlot(c, *target2) : 0});
                              c.commands().dispatch(dispatch[0], dispatch[1], 1);
                          });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        return pass;
    };
    if (!a.lutsWritten) {
        auto t =
            lutPass("sky_transmittance", pipelines.skyTransmittance, &ids.skyTransmittance, nullptr,
                    {gpu::kSkyTransmittanceWidth / 8, gpu::kSkyTransmittanceHeight / 8});
        ids.skyTransmittance = t.write(ids.skyTransmittance, rg::Access::StorageWrite, kCompute);
        auto m = lutPass("sky_multiple_scattering", pipelines.skyMultiScattering,
                         &ids.skyMultiScattering, nullptr,
                         {gpu::kSkyMultiScatteringSize / 8, gpu::kSkyMultiScatteringSize / 8});
        m.read(ids.skyTransmittance, rg::Access::SampledRead, kCompute);
        ids.skyMultiScattering =
            m.write(ids.skyMultiScattering, rg::Access::StorageWrite, kCompute);
    }
    if (a.skyViewDirty) {
        auto v = lutPass("sky_view", pipelines.skyView, &ids.skyView, nullptr,
                         {gpu::kSkyViewWidth / 8, (gpu::kSkyViewHeight + 7) / 8});
        v.read(ids.skyTransmittance, rg::Access::SampledRead, kCompute);
        v.read(ids.skyMultiScattering, rg::Access::SampledRead, kCompute);
        ids.skyView = v.write(ids.skyView, rg::Access::StorageWrite, kCompute);
        auto i = lutPass("sky_importance", pipelines.skyImportance, nullptr, nullptr, {1, 1});
        i.read(ids.skyView, rg::Access::SampledRead, kCompute);
        ids.skyImportance = i.write(ids.skyImportance, rg::Access::StorageWrite, kCompute);
    }
    auto ap = lutPass("aerial_perspective", pipelines.aerialPerspective, &ids.aerialScattering,
                      &ids.aerialTransmittance,
                      {gpu::kAerialPerspectiveSize / 8, gpu::kAerialPerspectiveSize / 8});
    ap.read(ids.skyTransmittance, rg::Access::SampledRead, kCompute);
    ap.read(ids.skyMultiScattering, rg::Access::SampledRead, kCompute);
    if (ids.tlas.isValid()) {
        ap.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
    }
    ids.aerialScattering = ap.write(ids.aerialScattering, rg::Access::StorageWrite, kCompute);
    ids.aerialTransmittance = ap.write(ids.aerialTransmittance, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::readSky(rg::PassBuilder& pass, rg::ShaderStages stages) const {
    if (!atmosphere.active) {
        return;
    }
    for (const rg::TextureId t : {ids.skyView, ids.aerialScattering, ids.aerialTransmittance}) {
        pass.read(t, rg::Access::SampledRead, stages);
    }
    pass.read(ids.skyImportance, rg::Access::StorageRead, stages);
}

void Renderer::Impl::finishSky() {
    const AtmosphereResources& a = atmosphere;
    if (!a.active) {
        return;
    }
    for (const rg::TextureId t : {ids.skyTransmittance, ids.skyMultiScattering, ids.skyView,
                                  ids.aerialScattering, ids.aerialTransmittance}) {
        graph.exportTexture(t, kSampled);
    }
    graph.exportBuffer(ids.skyImportance, kStorageRead);
}

} // namespace kagami::renderer

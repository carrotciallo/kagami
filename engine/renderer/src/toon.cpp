// SPDX-License-Identifier: Apache-2.0
// The key light of toon surfaces (docs/rendering.md §4.6): the parameters of the shading models,
// and toon_visibility, toon_temporal and toon_shade, declared only in frames where a toon instance
// may be on screen.

#include "history_textures.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string_view>
#include <variant>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};

/// Index in the uploaded lights of the toon key light, or gpu::kNoToonKey; an error for more than
/// one or a rect light.
Result<std::uint32_t> toonKeyIndex(std::span<const LightDesc> lights) {
    const auto isKey = [](const LightDesc& l) { return l.toonKey; };
    const auto key = std::ranges::find_if(lights, isKey);
    if (key == lights.end()) {
        return gpu::kNoToonKey;
    }
    if (key->type == LightType::Rect || std::ranges::count_if(lights, isKey) > 1) {
        return makeError(ErrorCode::InvalidArgument,
                         "a frame has at most one toon key light, directional or spot");
    }
    // buildLights puts the directional lights first and keeps the order otherwise.
    const auto directional = [](const LightDesc& l) { return l.type == LightType::Directional; };
    const auto before = lights.first(static_cast<std::size_t>(key - lights.begin()));
    const auto directionalBefore = std::ranges::count_if(before, directional);
    if (directional(*key)) {
        return static_cast<std::uint32_t>(directionalBefore);
    }
    return static_cast<std::uint32_t>(std::ranges::count_if(lights, directional) +
                                      std::ssize(before) - directionalBefore);
}

[[nodiscard]] gpu::Float3 float3(const std::array<float, 3>& v) {
    return {v[0], v[1], v[2]};
}

[[nodiscard]] bool allFinite(std::initializer_list<float> values) {
    return std::ranges::all_of(values, [](float v) { return std::isfinite(v); });
}

[[nodiscard]] bool validHighlight(const ToonHair::Highlight& h) {
    return allFinite({h.color[0], h.color[1], h.color[2], h.shift, h.exponent}) &&
           h.exponent >= 1.0F;
}

/// Sets the members of `out` that only `model` has.
struct ToonModelWriter {
    gpu::ToonRecord& out; // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members): a visitor.

    Result<void> operator()(const ToonGeneric& /*model*/) const {
        out.model = gpu::kToonGeneric;
        return {};
    }
    Result<void> operator()(const ToonFace& face) const {
        if (!face.sdf.isValid()) {
            return makeError(ErrorCode::InvalidArgument, "a toon face needs its SDF image");
        }
        out.model = gpu::kToonFace;
        return {};
    }
    Result<void> operator()(const ToonHair& hair) const {
        if (!validHighlight(hair.primary) || !validHighlight(hair.secondary) ||
            !std::isfinite(hair.shiftImageScale)) {
            return makeError(ErrorCode::InvalidArgument,
                             "toon hair highlights must be finite with exponents >= 1");
        }
        out.model = gpu::kToonHair;
        out.highlightShiftTextureScale = hair.shiftImageScale;
        out.primaryColor = float3(hair.primary.color);
        out.primaryShift = hair.primary.shift;
        out.primaryExponent = hair.primary.exponent;
        out.secondaryColor = float3(hair.secondary.color);
        out.secondaryShift = hair.secondary.shift;
        out.secondaryExponent = hair.secondary.exponent;
        return {};
    }
};

} // namespace

Result<gpu::ToonRecord> toonRecord(const ToonDesc& toon) {
    const auto within = [](float v, float most) { return v >= 0.0F && v <= most; }; // Not NaN.
    const auto unit = [&](float v) { return within(v, 1.0F); };
    if (!allFinite({toon.shadeColor[0], toon.shadeColor[1], toon.shadeColor[2], toon.shadingShift,
                    toon.shadingShiftTextureScale, toon.rimColor[0], toon.rimColor[1],
                    toon.rimColor[2], toon.rimLightingMix, toon.rimFresnelPower, toon.rimLift,
                    toon.specularStrength, toon.outline.color[0], toon.outline.color[1],
                    toon.outline.color[2], toon.depthRim.color[0], toon.depthRim.color[1],
                    toon.depthRim.color[2]}) ||
        !unit(toon.shadingToony) || !unit(toon.shadowStrength) || !unit(toon.specularToony) ||
        !unit(toon.throughHair) || toon.rimFresnelPower < 0.0F || toon.specularStrength < 0.0F ||
        !within(toon.outline.width, 4.0F) || !within(toon.depthRim.width, 16.0F)) {
        return makeError(
            ErrorCode::InvalidArgument,
            "toon parameters must be finite, shadingToony, shadowStrength, "
            "specularToony and throughHair in [0, 1], rimFresnelPower and specularStrength "
            "non-negative, the outline's width in [0, 4] and the depth rim's in "
            "[0, 16]");
    }
    gpu::ToonRecord record{.shadowStrength = toon.shadowStrength,
                           .shadeColor = float3(toon.shadeColor),
                           .shadingShift = toon.shadingShift,
                           .shadingToony = toon.shadingToony,
                           .shadingShiftTextureScale = toon.shadingShiftTextureScale,
                           .rimColor = float3(toon.rimColor),
                           .rimLightingMix = toon.rimLightingMix,
                           .rimFresnelPower = toon.rimFresnelPower,
                           .rimLift = toon.rimLift,
                           .specularStrength = toon.specularStrength,
                           .specularToony = toon.specularToony,
                           .outlineWidth = toon.outline.width,
                           .outlineColor = float3(toon.outline.color),
                           .depthRimWidth = toon.depthRim.width,
                           .depthRimColor = float3(toon.depthRim.color),
                           .throughHair = toon.throughHair};
    return std::visit(ToonModelWriter{record}, toon.model).transform([&] { return record; });
}

Result<std::uint32_t> Renderer::Impl::gatherToon(const FrameDesc& frame) {
    scratchToonMaterials.clear();
    const auto key = toonKeyIndex(frame.lights);
    // Converge frames keep the physical material (RFC 0003 §3.2).
    if (!key || *key == gpu::kNoToonKey || !frame.directLighting ||
        frame.accumulation == Accumulation::Converge) {
        return key ? gpu::kNoToonKey : key;
    }
    scratchToonMaterials.assign(materialCount, gpu::ToonRecord{});
    materials.forEach(
        [&](MaterialId id, const MaterialGpu& m) { scratchToonMaterials[id.index()] = m.toon; });
    return key;
}

bool Renderer::Impl::toonInView(const gpu::FrameConstants& constants) const {
    if (constants.toonKey == gpu::kNoToonKey) {
        return false;
    }
    return std::ranges::any_of(scratchInstances, [&](const gpu::InstanceRecord& instance) {
        if ((scratchMaterials[instance.material].flags & gpu::kMaterialToon) == 0U) {
            return false;
        }
        const gpu::MeshRecord& mesh = scratchMeshes[instance.mesh];
        const gpu::Float3 c = mesh.boundsCenter;
        const auto& m = instance.objectToWorld.rows;
        const Vec3 center{(m[0].x * c.x) + (m[0].y * c.y) + (m[0].z * c.z) + m[0].w,
                          (m[1].x * c.x) + (m[1].y * c.y) + (m[1].z * c.z) + m[1].w,
                          (m[2].x * c.x) + (m[2].y * c.y) + (m[2].z * c.z) + m[2].w};
        const float scale =
            std::sqrt(std::max({(m[0].x * m[0].x) + (m[1].x * m[1].x) + (m[2].x * m[2].x),
                                (m[0].y * m[0].y) + (m[1].y * m[1].y) + (m[2].y * m[2].y),
                                (m[0].z * m[0].z) + (m[1].z * m[1].z) + (m[2].z * m[2].z)}));
        return std::ranges::all_of(constants.frustumPlanes, [&](const gpu::Float4& p) {
            return (p.x * center.x) + (p.y * center.y) + (p.z * center.z) + p.w >=
                   -mesh.boundsRadius * scale;
        });
    });
}

Result<void> Renderer::Impl::ensureToonHistory(platform::Extent extent) {
    if (toonHistory[0].texture.isValid()) {
        return {};
    }
    toonValid = false;
    auto next = allocateHistoryTextures<2>(*device, [&](std::size_t) {
        return rhi::TextureDesc{.width = extent.width,
                                .height = extent.height,
                                .format = rhi::Format::Rg16Float,
                                .usage = rhi::TextureUsage::Storage,
                                .category = rhi::MemoryCategory::TransientTargets,
                                .debugName = "toon_history"};
    });
    if (!next) {
        return std::unexpected(next.error());
    }
    for (HistoryBuffer& surfaces : toonSurfaces) {
        auto buffer = device->createBuffer(rhi::BufferDesc{
            .size = std::uint64_t{extent.width} * extent.height * sizeof(gpu::ToonSurface),
            .usage = rhi::BufferUsage::Storage,
            .category = rhi::MemoryCategory::TransientTargets,
            .debugName = "toon_surfaces"});
        if (!buffer) {
            retireHistoryTextures(*device, *next);
            retireToonHistory();
            return std::unexpected(buffer.error());
        }
        surfaces = {.buffer = *buffer};
    }
    toonHistory = *next;
    return {};
}

void Renderer::Impl::retireToonHistory() {
    retireHistoryTextures(*device, toonHistory);
    for (HistoryBuffer& surfaces : toonSurfaces) {
        device->destroyBuffer(surfaces.buffer);
        surfaces = {};
    }
}

void Renderer::Impl::declareToon(const FrameDesc& frame, bool reset) {
    if (!toonPass) {
        return;
    }
    const bool mean = frame.accumulation == Accumulation::Mean;
    const bool restart = reset || !toonValid || frame.accumulation != lastAccumulation;
    const auto importHistory = [&](const HistoryTexture& h, std::string_view name) {
        return graph.importTexture(
            h.texture,
            rg::ImportDesc{.state = h.written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    FrameIds::Toon& t = ids.toon;
    t.historyIn = importHistory(toonHistory.at(historyParity), "toon_history_in");
    t.historyOut = importHistory(toonHistory.at(1 - historyParity), "toon_history_out");
    const auto importSurfaces = [&](const HistoryBuffer& h, std::string_view name) {
        return graph.importBuffer(
            h.buffer,
            rg::ImportDesc{.state = h.written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    t.surfacesIn = importSurfaces(toonSurfaces.at(historyParity), "toon_surfaces_in");
    t.surfacesOut = importSurfaces(toonSurfaces.at(1 - historyParity), "toon_surfaces_out");
    t.sample = createTarget(rhi::Format::R16Float, rhi::TextureUsage::Storage, "toon_sample");
    t.filtered = createTarget(rhi::Format::Rg16Float, rhi::TextureUsage::Storage, "toon_filtered");
    {
        auto pass =
            graph.addPass("toon_visibility", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.toonVisibility);
                c.commands().pushConstants(
                    gpu::ToonParams{.frame = frameAddress,
                                    .gbuffer = gbufferSlots(c),
                                    .sample = storageSlot(c, ids.toon.sample)});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readShading(pass);
        t.sample = pass.write(t.sample, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass(
            "toon_temporal", rhi::QueueType::Graphics, [this, mean, restart](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.toonTemporal);
                c.commands().pushConstants(gpu::ToonParams{
                    .frame = frameAddress,
                    .gbuffer = gbufferSlots(c),
                    .surfaces = device->bufferAddress(c.buffer(ids.toon.surfacesIn)),
                    .surfacesOut = device->bufferAddress(c.buffer(ids.toon.surfacesOut)),
                    .motion = storageSlot(c, ids.motion),
                    .sample = storageSlot(c, ids.toon.sample),
                    .historyIn = storageSlot(c, ids.toon.historyIn),
                    .historyOut = storageSlot(c, ids.toon.historyOut),
                    .filtered = storageSlot(c, ids.toon.filtered),
                    .reset = restart ? 1U : 0U,
                    .mean = mean ? 1U : 0U});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        for (const rg::TextureId id : ids.gbuffer) {
            pass.read(id, rg::Access::StorageRead, kCompute);
        }
        for (const rg::TextureId id : {ids.visibility, ids.motion, t.sample, t.historyIn}) {
            pass.read(id, rg::Access::StorageRead, kCompute);
        }
        pass.read(t.surfacesIn, rg::Access::StorageRead, kCompute);
        t.surfacesOut = pass.write(t.surfacesOut, rg::Access::StorageWrite, kCompute);
        t.historyOut = pass.write(t.historyOut, rg::Access::StorageWrite, kCompute);
        t.filtered = pass.write(t.filtered, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass =
            graph.addPass("toon_shade", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.toonShade);
                c.commands().pushConstants(
                    gpu::ToonParams{.frame = frameAddress,
                                    .gbuffer = gbufferSlots(c),
                                    .filtered = storageSlot(c, ids.toon.filtered),
                                    .emission = storageSlot(c, ids.signals.emission),
                                    .diffuseAlbedo = storageSlot(c, ids.signals.diffuseAlbedo),
                                    .specularAlbedo = storageSlot(c, ids.signals.specularAlbedo)});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readShading(pass);
        pass.read(t.filtered, rg::Access::StorageRead, kCompute);
        for (rg::TextureId* signal :
             {&ids.signals.diffuseAlbedo, &ids.signals.specularAlbedo, &ids.signals.emission}) {
            *signal = pass.write(*signal, rg::Access::StorageWrite, kCompute);
        }
    }
    graph.exportTexture(t.historyIn, kComputeRead);
    graph.exportTexture(t.historyOut, kComputeRead);
    graph.exportBuffer(t.surfacesIn, kComputeRead);
    graph.exportBuffer(t.surfacesOut, kComputeRead);
}

} // namespace kagami::renderer

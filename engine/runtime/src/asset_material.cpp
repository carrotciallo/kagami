// SPDX-License-Identifier: Apache-2.0
// Standalone cooked material (.kmat) loading, material descriptor building, and manifest hash
// queries for hot-reload (RFC 0006 §2 F7, F8).

#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/tsnc.hpp>

#include <array>
#include <format>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::runtime {
namespace {

[[nodiscard]] renderer::AlphaMode alphaModeOf(cooked::AlphaMode mode) {
    switch (mode) {
    case cooked::AlphaMode::Opaque:
        return renderer::AlphaMode::Opaque;
    case cooked::AlphaMode::Mask:
        return renderer::AlphaMode::Mask;
    case cooked::AlphaMode::Blend:
        return renderer::AlphaMode::Blend;
    }
    return renderer::AlphaMode::Opaque;
}

[[nodiscard]] std::array<float, 3> rgb(const Vec3& color) {
    return {color.x, color.y, color.z};
}

/// Without the textures, as toonDesc().
[[nodiscard]] renderer::ToonModel toonModel(const cooked::ToonMaterial& toon) {
    switch (toon.model) {
    case cooked::ToonModel::Generic:
        return renderer::ToonGeneric{};
    case cooked::ToonModel::Face:
        return renderer::ToonFace{};
    case cooked::ToonModel::Hair:
        return renderer::ToonHair{.primary = {.color = rgb(toon.primaryColor),
                                              .shift = toon.primaryShift,
                                              .exponent = toon.primaryExponent},
                                  .secondary = {.color = rgb(toon.secondaryColor),
                                                .shift = toon.secondaryShift,
                                                .exponent = toon.secondaryExponent},
                                  .shiftImageScale = toon.highlightShiftTextureScale};
    }
    return renderer::ToonGeneric{};
}

/// giEqualization waits for the ambient probe (RFC 0003 §3.5).
[[nodiscard]] renderer::ToonDesc toonDesc(const cooked::ToonMaterial& toon) {
    return {.model = toonModel(toon),
            .shadeColor = rgb(toon.shadeColor),
            .shadingShift = toon.shadingShift,
            .shadingToony = toon.shadingToony,
            .shadingShiftTextureScale = toon.shadingShiftTextureScale,
            .rimColor = rgb(toon.rimColor),
            .rimLightingMix = toon.rimLightingMix,
            .rimFresnelPower = toon.rimFresnelPower,
            .rimLift = toon.rimLift,
            .shadowStrength = toon.shadowStrength,
            .specularStrength = toon.specularStrength,
            .specularToony = toon.specularToony,
            .outline = {.width = toon.outlineWidth, .color = rgb(toon.outlineColor)},
            .depthRim = {.width = toon.depthRimWidth, .color = rgb(toon.depthRimColor)},
            .throughHair = toon.throughHair};
}

[[nodiscard]] Result<void> bindNeuralSlots(const cooked::Material& material,
                                           std::span<const renderer::ImageId> ids,
                                           renderer::MaterialDesc& desc) {
    for (std::size_t i = 0; i < material.neuralMapSlots.size(); ++i) {
        const std::uint32_t slot = material.neuralMapSlots.at(i);
        if (slot == cooked::kNeuralSlotNone) {
            continue;
        }
        if (i >= ids.size()) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("material neural map index {} exceeds .ktsnc map count {}",
                                         i, ids.size()));
        }
        if (slot == cooked::kNeuralSlotBaseColor) {
            desc.baseColor = ids[i];
        } else if (slot == cooked::kNeuralSlotNormal) {
            desc.normal = ids[i];
        } else if (slot == cooked::kNeuralSlotMetalRough) {
            desc.metalRough = ids[i];
        } else if (slot == cooked::kNeuralSlotEmissive) {
            desc.emissiveImage = ids[i];
        } else {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("unknown material neural map slot {}", slot));
        }
    }
    return {};
}

} // namespace

Result<std::span<const renderer::ImageId>>
AssetLibrary::uploadNeuralTextureSet(renderer::Renderer& renderer, const Guid& guid,
                                     Hash128* outHash) {
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound,
                         "neural texture set not in the manifest: " + toString(guid));
    }
    const Hash128 content = Manifest::hashOf(*entry);
    if (outHash != nullptr) {
        *outHash = content;
    }
    if (const auto it = neuralSets_.find(content); it != neuralSets_.end()) {
        return std::span<const renderer::ImageId>(it->second);
    }
    auto bytes = readArtifact(directory_, *entry, cooked::AssetType::NeuralTextureSet);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto set = readTsnc(*bytes);
    if (!set) {
        return std::unexpected(set.error());
    }
    auto ids = uploadTsncTextureSet(renderer, *set, {}, Manifest::nameOf(*entry));
    if (!ids) {
        return std::unexpected(ids.error());
    }
    const auto [it, inserted] = neuralSets_.emplace(content, std::move(*ids));
    return std::span<const renderer::ImageId>(it->second);
}

Result<renderer::MaterialDesc> AssetLibrary::buildMaterialDesc(renderer::Renderer& renderer,
                                                               const cooked::Material& material,
                                                               const cooked::ToonMaterial* toon,
                                                               Hash128* outNeuralSet) {
    const auto bindTextures =
        [&](std::span<const std::pair<Guid, renderer::ImageId*>> slots) -> Result<void> {
        for (const auto& [guid, slot] : slots) {
            if (guid.isNull()) {
                continue;
            }
            auto id = uploadImage(renderer, guid, true);
            if (!id) {
                return std::unexpected(id.error());
            }
            *slot = *id;
        }
        return {};
    };
    renderer::MaterialDesc desc{
        .baseColorFactor = {material.baseColorFactor.x, material.baseColorFactor.y,
                            material.baseColorFactor.z, material.baseColorFactor.w},
        .emissive = {material.emissive.x, material.emissive.y, material.emissive.z},
        .metallic = material.metallic,
        .roughness = material.roughness,
        .normalScale = material.normalScale,
        .specular = material.specular,
        .alphaMode = alphaModeOf(material.alphaMode),
        .alphaCutoff = material.alphaCutoff,
        .doubleSided = material.doubleSided != 0,
        .specularColor = {material.specularColor.x, material.specularColor.y,
                          material.specularColor.z},
        .ior = material.ior,
        .transmission = material.transmission,
        .thickness = material.thickness,
        .attenuationDistance = material.attenuationDistance,
        .attenuationColor = {material.attenuationColor.x, material.attenuationColor.y,
                             material.attenuationColor.z},
        .dispersion = material.dispersion,
        .clearcoat = material.clearcoat,
        .clearcoatRoughness = material.clearcoatRoughness,
        .clearcoatNormalScale = material.clearcoatNormalScale,
        .sheenColor = {material.sheenColor.x, material.sheenColor.y, material.sheenColor.z},
        .sheenRoughness = material.sheenRoughness,
        .anisotropyStrength = material.anisotropyStrength,
        .anisotropyRotation = material.anisotropyRotation,
        .iridescence = material.iridescence,
        .iridescenceIor = material.iridescenceIor,
        .iridescenceThicknessMin = material.iridescenceThicknessMin,
        .iridescenceThicknessMax = material.iridescenceThicknessMax,
        .diffuseTransmission = material.diffuseTransmission,
        .diffuseTransmissionColor = {material.diffuseTransmissionColor.x,
                                     material.diffuseTransmissionColor.y,
                                     material.diffuseTransmissionColor.z},
        .subsurfaceRadius = {material.subsurfaceRadius.x, material.subsurfaceRadius.y,
                             material.subsurfaceRadius.z},
        .waveSlope = material.waveSlope,
        .waveLength = material.waveLength,
        .acoustic = static_cast<gpu::Acoustic>(material.acoustic)};
    const std::array textureSlots{
        std::pair{material.baseColor, &desc.baseColor},
        std::pair{material.normal, &desc.normal},
        std::pair{material.metalRough, &desc.metalRough},
        std::pair{material.emissiveTexture, &desc.emissiveImage},
        std::pair{material.transmissionTexture, &desc.transmissionImage},
        std::pair{material.thicknessTexture, &desc.thicknessImage},
        std::pair{material.clearcoatTexture, &desc.clearcoatImage},
        std::pair{material.clearcoatRoughnessTexture, &desc.clearcoatRoughnessImage},
        std::pair{material.clearcoatNormalTexture, &desc.clearcoatNormalImage},
        std::pair{material.sheenColorTexture, &desc.sheenColorImage},
        std::pair{material.sheenRoughnessTexture, &desc.sheenRoughnessImage},
        std::pair{material.anisotropyTexture, &desc.anisotropyImage},
        std::pair{material.iridescenceTexture, &desc.iridescenceImage},
        std::pair{material.iridescenceThicknessTexture, &desc.iridescenceThicknessImage},
        std::pair{material.diffuseTransmissionTexture, &desc.diffuseTransmissionImage},
        std::pair{material.diffuseTransmissionColorTexture, &desc.diffuseTransmissionColorImage}};
    if (auto bound = bindTextures(textureSlots); !bound) {
        return std::unexpected(bound.error());
    }
    if (!material.neuralTextureSet.isNull()) {
        auto neuralIds = uploadNeuralTextureSet(renderer, material.neuralTextureSet, outNeuralSet);
        if (!neuralIds) {
            return std::unexpected(neuralIds.error());
        }
        if (auto bound = bindNeuralSlots(material, *neuralIds, desc); !bound) {
            return std::unexpected(bound.error());
        }
    }
    if (toon != nullptr) {
        renderer::ToonDesc& t = desc.toon.emplace(toonDesc(*toon));
        std::vector slots{std::pair{toon->shadeMultiplyTexture, &t.shadeMultiply},
                          std::pair{toon->shadingShiftTexture, &t.shadingShiftImage},
                          std::pair{toon->rimMultiplyTexture, &t.rimMultiply},
                          std::pair{toon->shadowMaskTexture, &t.shadowMask}};
        if (auto* face = std::get_if<renderer::ToonFace>(&t.model)) {
            slots.emplace_back(toon->faceTexture, &face->sdf);
        }
        if (auto* hair = std::get_if<renderer::ToonHair>(&t.model)) {
            slots.emplace_back(toon->highlightShiftTexture, &hair->shiftImage);
        }
        if (auto bound = bindTextures(slots); !bound) {
            return std::unexpected(bound.error());
        }
    }
    return desc;
}

Result<renderer::MaterialId> AssetLibrary::loadMaterial(renderer::Renderer& renderer,
                                                        const Guid& guid) {
    if (const auto it = materials_.find(guid); it != materials_.end()) {
        return it->second.id;
    }
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound, "material not in the manifest: " + toString(guid));
    }
    auto bytes = readArtifact(directory_, *entry, cooked::AssetType::Material);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto cooked = readCookedMaterial(*bytes);
    if (!cooked) {
        return std::unexpected(cooked.error());
    }
    Hash128 neuralHash{};
    auto desc = buildMaterialDesc(renderer, cooked->material,
                                  cooked->toon ? &*cooked->toon : nullptr, &neuralHash);
    if (!desc) {
        releaseUnused(renderer);
        return std::unexpected(desc.error());
    }
    auto id = renderer.addMaterial(*desc);
    if (!id) {
        releaseUnused(renderer);
        return std::unexpected(id.error());
    }
    materials_.emplace(
        guid, StandaloneMaterial{
                  .version = versionOf(*entry), .neuralSet = neuralHash, .id = *id, .desc = *desc});
    return *id;
}

Result<void> AssetLibrary::editMaterial(renderer::Renderer& renderer, const Guid& guid,
                                        const CookedMaterial& material) {
    const auto it = materials_.find(guid);
    if (it == materials_.end()) {
        return makeError(ErrorCode::NotFound, "material not resident: " + toString(guid));
    }
    StandaloneMaterial& resident = it->second;
    Hash128 neuralHash{};
    return buildMaterialDesc(renderer, material.material, material.toon ? &*material.toon : nullptr,
                             &neuralHash)
        .and_then([&](const renderer::MaterialDesc& desc) {
            return renderer.updateMaterial(resident.id, desc).transform([&] {
                resident.neuralSet = neuralHash;
                resident.desc = desc;
                releaseUnused(renderer);
            });
        });
}

std::optional<renderer::MaterialId> AssetLibrary::findMaterial(const Guid& guid) const {
    const auto it = materials_.find(guid);
    return it != materials_.end() ? std::optional(it->second.id) : std::nullopt;
}

std::optional<Hash128> AssetLibrary::assetHash(const Guid& guid) const {
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    return entry != nullptr ? std::optional(Manifest::hashOf(*entry)) : std::nullopt;
}

} // namespace kagami::runtime

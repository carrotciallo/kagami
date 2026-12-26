// SPDX-License-Identifier: Apache-2.0
// Cooked asset loading through the manifest, and frame-boundary hot reload.
#include "asset_unloading.hpp"
#include "texture_format.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/ktx2.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <limits>
#include <string>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::runtime {
namespace {

[[nodiscard]] Result<std::filesystem::file_time_type>
modifiedTime(const std::filesystem::path& path) {
    std::error_code error;
    const auto time = std::filesystem::last_write_time(path, error);
    if (error) {
        return makeError(ErrorCode::Io, std::format("{}: {}", path.string(), error.message()));
    }
    return time;
}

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

[[nodiscard]] std::optional<std::uint32_t> skinOf(std::uint32_t skin) {
    return skin == cooked::kNoSkin ? std::nullopt : std::optional(skin);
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

} // namespace

Result<AssetLibrary> AssetLibrary::open(std::filesystem::path directory) {
    const std::filesystem::path path = directory / "manifest.bin";
    auto time = modifiedTime(path);
    if (!time) {
        return std::unexpected(time.error());
    }
    auto bytes = platform::readFile(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto manifest = readManifest(*bytes);
    if (!manifest) {
        return std::unexpected(manifest.error());
    }
    AssetLibrary library;
    library.directory_ = std::move(directory);
    library.manifest_ = std::move(*manifest);
    library.manifestTime_ = *time;
    library.manifestHash_ = hash128(*bytes);
    return library;
}

Result<renderer::ImageId> AssetLibrary::uploadImage(renderer::Renderer& renderer, const Guid& guid,
                                                    bool stream) {
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound, "texture not in the manifest: " + toString(guid));
    }
    const Hash128 content = Manifest::hashOf(*entry);
    if (const auto it = images_.find({.content = content, .streamed = false});
        it != images_.end()) {
        return it->second;
    }
    if (stream && reader_) {
        if (const auto it = images_.find({.content = content, .streamed = true});
            it != images_.end()) {
            return it->second;
        }
        auto id = streamImage(renderer, *reader_, *entry);
        if (!id) {
            return std::unexpected(id.error());
        }
        // A small texture is only tail, so it is whole.
        images_.emplace(ImageKey{.content = content, .streamed = streamed_.contains(*id)}, *id);
        return *id;
    }
    auto bytes = readArtifact(directory_, *entry, cooked::AssetType::Texture);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto texture = readKtx2(*bytes);
    if (!texture) {
        return std::unexpected(texture.error());
    }
    auto id = renderer.addImage(renderer::ImageData{.width = texture->width,
                                                    .height = texture->height,
                                                    .format = formatOf(texture->format),
                                                    .mips = texture->levels,
                                                    .name = Manifest::nameOf(*entry)});
    if (!id) {
        return std::unexpected(id.error());
    }
    images_.emplace(ImageKey{.content = content, .streamed = false}, *id);
    return *id;
}

Result<renderer::ImageId> AssetLibrary::loadImage(renderer::Renderer& renderer, const Guid& guid) {
    if (const auto it = textures_.find(guid); it != textures_.end()) {
        return it->second.image;
    }
    auto id = uploadImage(renderer, guid, false);
    if (!id) {
        return std::unexpected(id.error());
    }
    textures_.emplace(guid, Texture{.hash = Manifest::hashOf(*manifest_.find(guid)), .image = *id});
    return *id;
}

std::optional<renderer::ImageId> AssetLibrary::findImage(const Guid& guid) const {
    const auto it = textures_.find(guid);
    return it != textures_.end() ? std::optional(it->second.image) : std::nullopt;
}

Result<LightProfileAsset> AssetLibrary::loadLightProfile(renderer::Renderer& renderer,
                                                         const Guid& guid) {
    if (const auto it = profiles_.find(guid); it != profiles_.end()) {
        return it->second;
    }
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound, "IES profile not in the manifest: " + toString(guid));
    }
    auto bytes = readArtifact(directory_, *entry, cooked::AssetType::LightProfile);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto profile = readCookedLightProfile(*bytes);
    if (!profile) {
        return std::unexpected(profile.error());
    }
    const std::array mips{std::move(profile->texels)};
    auto id = renderer.addImage(renderer::ImageData{.width = cooked::kLightProfileWidth,
                                                    .height = cooked::kLightProfileHeight,
                                                    .format = rhi::Format::R16Float,
                                                    .mips = mips,
                                                    .name = Manifest::nameOf(*entry)});
    if (!id) {
        return std::unexpected(id.error());
    }
    const LightProfileAsset asset{
        .image = *id, .peakCandela = profile->peakCandela, .solidAngle = profile->solidAngle};
    profiles_.emplace(guid, asset);
    return asset;
}

const LightProfileAsset* AssetLibrary::findLightProfile(const Guid& guid) const {
    const auto it = profiles_.find(guid);
    return it != profiles_.end() ? &it->second : nullptr;
}

Result<void> AssetLibrary::uploadMaterials(renderer::Renderer& renderer,
                                           std::span<const cooked::Material> materials,
                                           std::span<const cooked::ToonMaterial> toon,
                                           std::vector<renderer::MaterialId>& uploaded) {
    uploaded.reserve(materials.size());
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
    for (const cooked::Material& material : materials) {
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
            std::pair{material.diffuseTransmissionColorTexture,
                      &desc.diffuseTransmissionColorImage}};
        if (auto bound = bindTextures(textureSlots); !bound) {
            return std::unexpected(bound.error());
        }
        const auto style =
            std::ranges::find(toon, uploaded.size(), &cooked::ToonMaterial::material);
        if (style != toon.end()) {
            renderer::ToonDesc& t = desc.toon.emplace(toonDesc(*style));
            std::vector slots{std::pair{style->shadeMultiplyTexture, &t.shadeMultiply},
                              std::pair{style->shadingShiftTexture, &t.shadingShiftImage},
                              std::pair{style->rimMultiplyTexture, &t.rimMultiply},
                              std::pair{style->shadowMaskTexture, &t.shadowMask}};
            if (auto* face = std::get_if<renderer::ToonFace>(&t.model)) {
                slots.emplace_back(style->faceTexture, &face->sdf);
            }
            if (auto* hair = std::get_if<renderer::ToonHair>(&t.model)) {
                slots.emplace_back(style->highlightShiftTexture, &hair->shiftImage);
            }
            if (auto bound = bindTextures(slots); !bound) {
                return std::unexpected(bound.error());
            }
        }
        auto id = renderer.addMaterial(desc);
        if (!id) {
            return std::unexpected(id.error());
        }
        uploaded.push_back(*id);
    }
    return {};
}

Result<renderer::MeshId> AssetLibrary::loadMesh(renderer::Renderer& renderer,
                                                const cooked::ManifestEntry& entry, bool mayEmit) {
    auto bytes = readArtifact(directory_, entry, cooked::AssetType::Mesh);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto mesh = readCookedMesh(*bytes);
    if (!mesh) {
        return std::unexpected(mesh.error());
    }
    if (reader_ && mesh->streamable()) {
        return streamMesh(renderer, entry, *mesh);
    }
    // Every cluster level; the VisBuffer selects the cut (docs/geometry.md §4.3).
    const std::vector<gpu::ClusterLod> lods = clusterLods(*mesh);
    // BLAS LOD1..3 (docs/geometry.md §3.2); the renderer builds each on first use.
    const std::vector<renderer::BlasLodData> blas = blasLods(*mesh);
    return renderer.addMesh(renderer::MeshData{.vertices = mesh->vertices,
                                               .indices = mesh->indices,
                                               .meshlets = mesh->meshlets.meshlets,
                                               .meshletVertices = mesh->meshlets.vertices,
                                               .meshletTriangles = mesh->meshlets.triangles,
                                               .clusterLods = lods,
                                               .levelBegin = mesh->levelBegin,
                                               .blasLods = blas,
                                               .name = Manifest::nameOf(entry),
                                               .finePage = std::nullopt,
                                               .influences = mesh->influences,
                                               .mayEmit = mayEmit});
}

Result<AssetPart> AssetLibrary::uploadPart(renderer::Renderer& renderer, const cooked::Part& part,
                                           std::span<const renderer::MaterialId> materials,
                                           std::string_view modelName,
                                           std::span<const cooked::Material> sourceMaterials) {
    const cooked::ManifestEntry* entry = manifest_.find(part.mesh);
    if (entry == nullptr || part.material >= materials.size()) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("model {} references a missing mesh or material", modelName));
    }
    const auto& material = sourceMaterials[part.material];
    const bool mayEmit =
        material.emissive.x > 0.0F || material.emissive.y > 0.0F || material.emissive.z > 0.0F;
    const Hash128 meshHash = Manifest::hashOf(*entry);
    auto meshId = meshes_.find(meshHash);
    if (meshId == meshes_.end()) {
        auto added = loadMesh(renderer, *entry, mayEmit);
        if (!added) {
            return std::unexpected(added.error());
        }
        meshId = meshes_.emplace(meshHash, ResidentMesh{.id = *added, .mayEmit = mayEmit}).first;
    } else if (mayEmit && !meshId->second.mayEmit) {
        auto bytes = readArtifact(directory_, *entry, cooked::AssetType::Mesh);
        if (!bytes) {
            return std::unexpected(bytes.error());
        }
        auto mesh = readCookedMesh(*bytes);
        if (!mesh) {
            return std::unexpected(mesh.error());
        }
        if (auto enabled =
                renderer.enableMeshEmission(meshId->second.id, mesh->vertices, mesh->indices);
            !enabled) {
            return std::unexpected(enabled.error());
        }
        meshId->second.mayEmit = true;
    }
    return AssetPart{
        .mesh = meshId->second.id, .material = materials[part.material], .skin = skinOf(part.skin)};
}

Result<std::shared_ptr<const animation::AnimationSet>>
AssetLibrary::loadAnimation(const Guid& guid) const {
    if (guid.isNull()) {
        return nullptr;
    }
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound, "animation not in the manifest: " + toString(guid));
    }
    return readArtifact(directory_, *entry, cooked::AssetType::Animation)
        .and_then([](const std::vector<std::byte>& bytes) {
            return animation::AnimationSet::load(bytes);
        })
        .transform([](animation::AnimationSet&& set) {
            return std::make_shared<const animation::AnimationSet>(std::move(set));
        });
}

Result<std::vector<std::byte>> AssetLibrary::read(const Guid& guid, cooked::AssetType type) const {
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound, "asset not in the manifest: " + toString(guid));
    }
    return readArtifact(directory_, *entry, type);
}

Result<std::shared_ptr<const audio::Sound>> AssetLibrary::loadSound(const Guid& guid) const {
    return read(guid, cooked::AssetType::Sound)
        .and_then([](const std::vector<std::byte>& bytes) { return audio::readSound(bytes); })
        .transform([](audio::Sound&& sound) {
            return std::make_shared<const audio::Sound>(std::move(sound));
        });
}

Result<SoundCue> AssetLibrary::loadSoundCue(const Guid& guid) const {
    return read(guid, cooked::AssetType::SoundCue)
        .and_then([](const std::vector<std::byte>& bytes) { return readCue(bytes); });
}

Result<MusicPiece> AssetLibrary::loadMusic(const Guid& guid) const {
    return read(guid, cooked::AssetType::Music).and_then([](const std::vector<std::byte>& bytes) {
        return readMusicPiece(bytes);
    });
}

Result<CameraTrack> AssetLibrary::loadCameraTrack(const Guid& guid) const {
    return read(guid, cooked::AssetType::CameraTrack)
        .and_then([](const std::vector<std::byte>& bytes) { return readCameraTrack(bytes); });
}

Result<Asset> AssetLibrary::upload(renderer::Renderer& renderer,
                                   const cooked::ManifestEntry& model) {
    Asset asset{.guid = model.guid,
                .name = std::string(Manifest::nameOf(model)),
                .version = versionOf(model)};
    if (auto uploaded = uploadModel(renderer, model, asset); !uploaded) {
        removeMaterials(renderer, asset);
        return std::unexpected(uploaded.error());
    }
    return asset;
}

Result<void> AssetLibrary::uploadModel(renderer::Renderer& renderer,
                                       const cooked::ManifestEntry& model, Asset& asset) {
    auto bytes = readArtifact(directory_, model, cooked::AssetType::Model);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto cooked = readCookedModel(*bytes);
    if (!cooked) {
        return std::unexpected(cooked.error());
    }
    if (auto materials =
            uploadMaterials(renderer, cooked->materials, cooked->toon, asset.materials);
        !materials) {
        return materials;
    }
    auto animation = loadAnimation(cooked->animation);
    if (!animation) {
        return std::unexpected(animation.error());
    }
    asset.animation = std::move(*animation);
    asset.headSkin = skinOf(cooked->headSkin);
    asset.boundsMin = cooked->boundsMin;
    asset.boundsMax = cooked->boundsMax;
    const auto missing = [&asset](const std::optional<std::uint32_t>& skin) {
        return skin && (asset.animation == nullptr || *skin >= asset.animation->skins().size());
    };
    if (missing(asset.headSkin)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("model {} references a missing head skin", asset.name));
    }
    asset.parts.reserve(cooked->parts.size());
    for (const cooked::Part& part : cooked->parts) {
        auto uploaded = uploadPart(renderer, part, asset.materials, asset.name, cooked->materials);
        if (!uploaded) {
            return std::unexpected(uploaded.error());
        }
        if (missing(uploaded->skin)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("model {} references a missing skin", asset.name));
        }
        asset.parts.push_back(*uploaded);
    }
    return {};
}

Hash128 AssetLibrary::versionOf(const cooked::ManifestEntry& model) const {
    BinaryWriter hashes;
    for (const Guid& guid : manifest_.dependenciesOf(model)) {
        const cooked::ManifestEntry* entry = manifest_.find(guid);
        hashes.u64(entry != nullptr ? entry->contentHash[0] : 0);
        hashes.u64(entry != nullptr ? entry->contentHash[1] : 0);
    }
    hashes.u64(model.contentHash[0]);
    hashes.u64(model.contentHash[1]);
    return hash128(hashes.view());
}

Result<std::uint32_t> AssetLibrary::load(renderer::Renderer& renderer, const Guid& model) {
    if (const auto index = find(model)) {
        return *index;
    }
    const cooked::ManifestEntry* entry = manifest_.find(model);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound, "model not in the manifest: " + toString(model));
    }
    auto asset = upload(renderer, *entry);
    if (!asset) {
        releaseUnused(renderer);
        return std::unexpected(asset.error());
    }
    return append(std::move(*asset));
}

std::uint32_t AssetLibrary::append(Asset asset) {
    const auto index = static_cast<std::uint32_t>(assets_.size());
    byGuid_.emplace(asset.guid, index);
    assets_.push_back(std::move(asset));
    return index;
}

Result<Registry> AssetLibrary::loadScene(renderer::Renderer& renderer, const Guid& scene) {
    constexpr double kAll = std::numeric_limits<double>::infinity();
    if (auto loaded = preload(renderer, scene, kAll); !loaded) {
        return std::unexpected(loaded.error());
    }
    return readArtifact(directory_, *manifest_.find(scene), cooked::AssetType::Scene)
        .and_then([](const std::vector<std::byte>& bytes) { return readCookedScene(bytes); })
        .transform([&scene](Registry registry) {
            registry.resource<Level>().scene = scene;
            return registry;
        });
}

Result<LoadProgress> AssetLibrary::preload(renderer::Renderer& renderer, const Guid& scene,
                                           double budgetSeconds) {
    const auto entries = renderDependencies(scene);
    if (!entries) {
        return std::unexpected(entries.error());
    }
    const auto start = std::chrono::steady_clock::now();
    LoadProgress progress{.total = entries->size()};
    bool any = false;
    for (const cooked::ManifestEntry* entry : *entries) {
        if (resident(*entry)) {
            ++progress.loaded;
            continue;
        }
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        if (any && elapsed.count() >= budgetSeconds) {
            continue; // Counts the others that are resident.
        }
        if (auto loaded = loadDependency(renderer, *entry); !loaded) {
            return std::unexpected(loaded.error());
        }
        any = true;
        ++progress.loaded;
    }
    return progress;
}

Result<std::vector<const cooked::ManifestEntry*>>
AssetLibrary::renderDependencies(const Guid& scene) const {
    std::vector<const cooked::ManifestEntry*> out;
    std::set<Guid> seen{scene};
    std::vector<Guid> scenes{scene};
    while (!scenes.empty()) {
        const cooked::ManifestEntry* entry = manifest_.find(scenes.back());
        scenes.pop_back();
        if (entry == nullptr) {
            return makeError(ErrorCode::NotFound, "scene not in the manifest: " + toString(scene));
        }
        for (const Guid& guid : manifest_.dependenciesOf(*entry)) {
            const cooked::ManifestEntry* dependency = manifest_.find(guid);
            if (dependency == nullptr) {
                return makeError(ErrorCode::NotFound,
                                 "scene dependency not in the manifest: " + toString(guid));
            }
            if (!seen.insert(guid).second) {
                continue;
            }
            switch (dependency->type) {
            case cooked::AssetType::Model:
            case cooked::AssetType::LightProfile:
            case cooked::AssetType::Texture:
            case cooked::AssetType::Environment:
                out.push_back(dependency);
                break;
            case cooked::AssetType::Scene:
                scenes.push_back(guid);
                break;
            case cooked::AssetType::Collider:
            case cooked::AssetType::PhysicsMaterial:
            case cooked::AssetType::Script:
            case cooked::AssetType::MotionGraph:
            case cooked::AssetType::Sequence: // Loaded by SimulationLibrary, like the four
                                              // above.
            case cooked::AssetType::Sound:    // Loaded when something plays it, like the two below.
            case cooked::AssetType::SoundCue:
            case cooked::AssetType::Music:
            case cooked::AssetType::Font: // Loaded for a UI, like the two below.
            case cooked::AssetType::FontSet:
            case cooked::AssetType::UiDocument:
            case cooked::AssetType::CameraTrack: // Loaded by a player of films.
                break;
            case cooked::AssetType::Animation:
            case cooked::AssetType::Mesh:
                return makeError(ErrorCode::InvalidArgument,
                                 "a scene depends on a part of a model: " + toString(guid));
            }
        }
    }
    return out;
}

bool AssetLibrary::resident(const cooked::ManifestEntry& entry) const {
    return byGuid_.contains(entry.guid) || profiles_.contains(entry.guid) ||
           textures_.contains(entry.guid) || environments_.contains(entry.guid);
}

Result<void> AssetLibrary::loadDependency(renderer::Renderer& renderer,
                                          const cooked::ManifestEntry& entry) {
    if (entry.type == cooked::AssetType::Model) {
        return load(renderer, entry.guid).transform([](std::uint32_t) {});
    }
    if (entry.type == cooked::AssetType::LightProfile) {
        return loadLightProfile(renderer, entry.guid).transform([](const LightProfileAsset&) {});
    }
    if (entry.type == cooked::AssetType::Environment) {
        return loadEnvironment(renderer, entry.guid).transform([](const EnvironmentAsset&) {});
    }
    return loadImage(renderer, entry.guid).transform([](renderer::ImageId) {});
}

Result<std::uint32_t> AssetLibrary::reload(renderer::Renderer& renderer) {
    if (directory_.empty()) {
        return 0U;
    }
    const std::filesystem::path path = directory_ / "manifest.bin";
    auto time = modifiedTime(path);
    if (!time) {
        return std::unexpected(time.error());
    }
    if (*time == manifestTime_) {
        return 0U; // Called every frame: a stat, not a read, when nothing was republished.
    }
    auto bytes = platform::readFile(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    // Also when this reload fails: the same file would only fail again in the next frame.
    manifestTime_ = *time;
    const Hash128 hash = hash128(*bytes);
    if (hash == manifestHash_) {
        return 0U;
    }
    auto manifest = readManifest(*bytes);
    if (!manifest) {
        return std::unexpected(manifest.error());
    }
    Manifest previousManifest = std::move(manifest_);
    manifest_ = std::move(*manifest);
    // Stage every replacement first: a failed upload leaves the old manifest and bindings.
    std::vector<std::pair<Guid, Texture>> textures;
    for (const auto& [guid, texture] : textures_) {
        const cooked::ManifestEntry* entry = manifest_.find(guid);
        if (entry == nullptr || Manifest::hashOf(*entry) == texture.hash) {
            continue; // Removed from the cook (kept as is) or unchanged.
        }
        auto replacement = uploadImage(renderer, guid, false);
        if (!replacement) {
            manifest_ = std::move(previousManifest);
            releaseUnused(renderer);
            return std::unexpected(replacement.error());
        }
        textures.emplace_back(guid,
                              Texture{.hash = Manifest::hashOf(*entry), .image = *replacement});
    }
    std::vector<std::pair<std::size_t, Asset>> replacements;
    for (std::size_t i = 0; i < assets_.size(); ++i) {
        const Asset& asset = assets_[i];
        const cooked::ManifestEntry* entry = manifest_.find(asset.guid);
        if (asset.version == Hash128{} || entry == nullptr || versionOf(*entry) == asset.version) {
            continue; // Procedural, removed from the cook (kept as is), or unchanged.
        }
        auto replacement = upload(renderer, *entry);
        if (!replacement) {
            for (const auto& [index, staged] : replacements) {
                removeMaterials(renderer, staged);
            }
            manifest_ = std::move(previousManifest);
            releaseUnused(renderer);
            return std::unexpected(replacement.error());
        }
        replacements.emplace_back(i, std::move(*replacement));
    }
    const auto reloaded = static_cast<std::uint32_t>(textures.size() + replacements.size());
    for (const auto& [guid, texture] : textures) {
        logInfo("hot reload: {}", Manifest::nameOf(*manifest_.find(guid)));
        textures_[guid] = texture;
    }
    for (auto& [index, replacement] : replacements) {
        logInfo("hot reload: {}", assets_[index].name);
        removeMaterials(renderer, assets_[index]);
        assets_[index] = std::move(replacement);
    }
    if (reloaded > 0) {
        releaseUnused(renderer);
    }
    manifestHash_ = hash;
    return reloaded;
}

} // namespace kagami::runtime

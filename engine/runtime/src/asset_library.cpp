// SPDX-License-Identifier: Apache-2.0
// Cooked asset loading through the manifest, and frame-boundary hot reload.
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
#include <format>
#include <string>
#include <system_error>
#include <utility>

namespace kagami::runtime {
namespace {

[[nodiscard]] rhi::Format formatOf(TextureFormat format) {
    switch (format) {
    case TextureFormat::Bc7Unorm:
        return rhi::Format::Bc7Unorm;
    case TextureFormat::Bc7Srgb:
        return rhi::Format::Bc7Srgb;
    case TextureFormat::Bc6hUfloat:
        return rhi::Format::Bc6hUfloat;
    }
    KAGAMI_ASSERT(false, "unknown texture format");
    return rhi::Format::Bc7Srgb;
}

[[nodiscard]] Hash128 hashOf(const cooked::ManifestEntry& entry) {
    return {.high = entry.contentHash[0], .low = entry.contentHash[1]};
}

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

Result<std::vector<std::byte>> AssetLibrary::readArtifact(const cooked::ManifestEntry& entry,
                                                          cooked::AssetType type) const {
    const std::string_view name = Manifest::nameOf(entry);
    if (entry.type != type) {
        return makeError(ErrorCode::InvalidArgument, std::format("asset {} ({}) has the wrong type",
                                                                 toString(entry.guid), name));
    }
    auto bytes = platform::readFile(directory_ / Manifest::pathOf(entry));
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    if (bytes->size() != entry.size || hash128(*bytes) != hashOf(entry)) {
        return makeError(ErrorCode::Io,
                         std::format("asset {} ({}) does not match its manifest hash",
                                     toString(entry.guid), name));
    }
    return bytes;
}

Result<renderer::ImageId> AssetLibrary::uploadImage(renderer::Renderer& renderer, const Guid& guid,
                                                    renderer::UploadMode mode) {
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound, "texture not in the manifest: " + toString(guid));
    }
    if (const auto it = images_.find(hashOf(*entry)); it != images_.end()) {
        return it->second;
    }
    auto bytes = readArtifact(*entry, cooked::AssetType::Texture);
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
                                                    .name = Manifest::nameOf(*entry)},
                                mode);
    if (!id) {
        return std::unexpected(id.error());
    }
    images_.emplace(hashOf(*entry), *id);
    return *id;
}

Result<renderer::ImageId> AssetLibrary::loadImage(renderer::Renderer& renderer, const Guid& guid,
                                                  renderer::UploadMode mode) {
    if (const auto it = textures_.find(guid); it != textures_.end()) {
        return it->second.image;
    }
    auto id = uploadImage(renderer, guid, mode);
    if (!id) {
        return std::unexpected(id.error());
    }
    textures_.emplace(guid, Texture{.hash = hashOf(*manifest_.find(guid)), .image = *id});
    return *id;
}

std::optional<renderer::ImageId> AssetLibrary::findImage(const Guid& guid) const {
    const auto it = textures_.find(guid);
    return it != textures_.end() ? std::optional(it->second.image) : std::nullopt;
}

Result<LightProfileAsset> AssetLibrary::loadLightProfile(renderer::Renderer& renderer,
                                                         const Guid& guid,
                                                         renderer::UploadMode mode) {
    if (const auto it = profiles_.find(guid); it != profiles_.end()) {
        return it->second;
    }
    const cooked::ManifestEntry* entry = manifest_.find(guid);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound, "IES profile not in the manifest: " + toString(guid));
    }
    auto bytes = readArtifact(*entry, cooked::AssetType::LightProfile);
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
                                                    .name = Manifest::nameOf(*entry)},
                                mode);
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

Result<std::vector<renderer::MaterialId>>
AssetLibrary::uploadMaterials(renderer::Renderer& renderer,
                              std::span<const cooked::Material> materials,
                              renderer::UploadMode mode) {
    std::vector<renderer::MaterialId> uploaded;
    uploaded.reserve(materials.size());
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
                                 material.subsurfaceRadius.z}};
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
        for (const auto& [guid, slot] : textureSlots) {
            if (guid.isNull()) {
                continue;
            }
            auto id = uploadImage(renderer, guid, mode);
            if (!id) {
                return std::unexpected(id.error());
            }
            *slot = *id;
        }
        auto id = renderer.addMaterial(desc);
        if (!id) {
            return std::unexpected(id.error());
        }
        uploaded.push_back(*id);
    }
    return uploaded;
}

Result<AssetPart> AssetLibrary::uploadPart(renderer::Renderer& renderer, const cooked::Part& part,
                                           std::span<const renderer::MaterialId> materials,
                                           std::string_view modelName, renderer::UploadMode mode) {
    const cooked::ManifestEntry* entry = manifest_.find(part.mesh);
    if (entry == nullptr || part.material >= materials.size()) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("model {} references a missing mesh or material", modelName));
    }
    const Hash128 meshHash = hashOf(*entry);
    auto meshId = meshes_.find(meshHash);
    if (meshId == meshes_.end()) {
        auto meshBytes = readArtifact(*entry, cooked::AssetType::Mesh);
        if (!meshBytes) {
            return std::unexpected(meshBytes.error());
        }
        auto mesh = readCookedMesh(*meshBytes);
        if (!mesh) {
            return std::unexpected(mesh.error());
        }
        // Every cluster level; the VisBuffer selects the cut (docs/geometry.md §4.3).
        const std::vector<gpu::ClusterLod> lods = clusterLods(*mesh);
        auto added =
            renderer.addMesh(renderer::MeshData{.vertices = mesh->vertices,
                                                .indices = mesh->indices,
                                                .meshlets = mesh->meshlets.meshlets,
                                                .meshletVertices = mesh->meshlets.vertices,
                                                .meshletTriangles = mesh->meshlets.triangles,
                                                .clusterLods = lods,
                                                .levelBegin = mesh->levelBegin,
                                                .name = Manifest::nameOf(*entry)},
                             mode);
        if (!added) {
            return std::unexpected(added.error());
        }
        meshId = meshes_.emplace(meshHash, *added).first;
    }
    return AssetPart{.mesh = meshId->second, .material = materials[part.material]};
}

Result<Asset> AssetLibrary::upload(renderer::Renderer& renderer, const cooked::ManifestEntry& model,
                                   renderer::UploadMode mode) {
    auto bytes = readArtifact(model, cooked::AssetType::Model);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto cooked = readCookedModel(*bytes);
    if (!cooked) {
        return std::unexpected(cooked.error());
    }
    auto materials = uploadMaterials(renderer, cooked->materials, mode);
    if (!materials) {
        return std::unexpected(materials.error());
    }
    Asset asset{.guid = model.guid,
                .name = std::string(Manifest::nameOf(model)),
                .parts = {},
                .boundsMin = cooked->boundsMin,
                .boundsMax = cooked->boundsMax,
                .version = versionOf(model)};
    asset.parts.reserve(cooked->parts.size());
    for (const cooked::Part& part : cooked->parts) {
        auto uploaded = uploadPart(renderer, part, *materials, asset.name, mode);
        if (!uploaded) {
            return std::unexpected(uploaded.error());
        }
        asset.parts.push_back(*uploaded);
    }
    return asset;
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

Result<std::uint32_t> AssetLibrary::load(renderer::Renderer& renderer, const Guid& model,
                                         renderer::UploadMode mode) {
    if (const auto index = find(model)) {
        return *index;
    }
    const cooked::ManifestEntry* entry = manifest_.find(model);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound, "model not in the manifest: " + toString(model));
    }
    auto asset = upload(renderer, *entry, mode);
    if (!asset) {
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
    const cooked::ManifestEntry* entry = manifest_.find(scene);
    if (entry == nullptr) {
        return makeError(ErrorCode::NotFound, "scene not in the manifest: " + toString(scene));
    }
    auto bytes = readArtifact(*entry, cooked::AssetType::Scene);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto registry = readCookedScene(*bytes);
    if (!registry) {
        return std::unexpected(registry.error());
    }
    for (const Guid& guid : manifest_.dependenciesOf(*entry)) {
        const cooked::ManifestEntry* dependency = manifest_.find(guid);
        if (dependency == nullptr) {
            return makeError(ErrorCode::NotFound,
                             "scene dependency not in the manifest: " + toString(guid));
        }
        Result<void> loaded;
        switch (dependency->type) {
        case cooked::AssetType::Model:
            loaded =
                load(renderer, guid, renderer::UploadMode::Bulk).transform([](std::uint32_t) {});
            break;
        case cooked::AssetType::LightProfile:
            loaded = loadLightProfile(renderer, guid, renderer::UploadMode::Bulk)
                         .transform([](const LightProfileAsset&) {});
            break;
        case cooked::AssetType::Texture:
            loaded = loadImage(renderer, guid, renderer::UploadMode::Bulk)
                         .transform([](renderer::ImageId) {});
            break;
        case cooked::AssetType::Mesh:
        case cooked::AssetType::Scene:
            loaded = makeError(ErrorCode::InvalidArgument,
                               "a scene depends on a mesh or scene: " + toString(guid));
            break;
        }
        if (!loaded) {
            return std::unexpected(loaded.error());
        }
    }
    return registry;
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
    const Hash128 hash = hash128(*bytes);
    if (hash == manifestHash_) {
        manifestTime_ = *time;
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
        if (entry == nullptr || hashOf(*entry) == texture.hash) {
            continue; // Removed from the cook (kept as is) or unchanged.
        }
        auto replacement = uploadImage(renderer, guid, renderer::UploadMode::Deferred);
        if (!replacement) {
            manifest_ = std::move(previousManifest);
            return std::unexpected(replacement.error());
        }
        textures.emplace_back(guid, Texture{.hash = hashOf(*entry), .image = *replacement});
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
            manifest_ = std::move(previousManifest);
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
        assets_[index] = std::move(replacement);
    }
    manifestTime_ = *time;
    manifestHash_ = hash;
    return reloaded;
}

} // namespace kagami::runtime

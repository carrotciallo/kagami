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

[[nodiscard]] Result<Manifest> readManifestFile(const std::filesystem::path& path) {
    auto bytes = platform::readFile(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    return readManifest(*bytes);
}

} // namespace

Result<AssetLibrary> AssetLibrary::open(std::filesystem::path directory) {
    const std::filesystem::path path = directory / "manifest.bin";
    auto time = modifiedTime(path);
    if (!time) {
        return std::unexpected(time.error());
    }
    auto manifest = readManifestFile(path);
    if (!manifest) {
        return std::unexpected(manifest.error());
    }
    AssetLibrary library;
    library.directory_ = std::move(directory);
    library.manifest_ = std::move(*manifest);
    library.manifestTime_ = *time;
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

Result<renderer::ImageId> AssetLibrary::image(renderer::Renderer& renderer, const Guid& guid) {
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
                                                    .name = Manifest::nameOf(*entry)});
    if (!id) {
        return std::unexpected(id.error());
    }
    images_.emplace(hashOf(*entry), *id);
    return *id;
}

Result<Asset> AssetLibrary::upload(renderer::Renderer& renderer,
                                   const cooked::ManifestEntry& model) {
    auto bytes = readArtifact(model, cooked::AssetType::Model);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto cooked = readCookedModel(*bytes);
    if (!cooked) {
        return std::unexpected(cooked.error());
    }
    std::vector<renderer::MaterialId> materials;
    for (const cooked::Material& m : cooked->materials) {
        renderer::MaterialDesc desc{.baseColorFactor = {m.baseColorFactor.x, m.baseColorFactor.y,
                                                        m.baseColorFactor.z, m.baseColorFactor.w},
                                    .emissive = {m.emissive.x, m.emissive.y, m.emissive.z},
                                    .metallic = m.metallic,
                                    .roughness = m.roughness,
                                    .normalScale = m.normalScale,
                                    .specular = m.specular};
        for (auto [guid, slot] :
             {std::pair{m.baseColor, &desc.baseColor}, std::pair{m.normal, &desc.normal},
              std::pair{m.metalRough, &desc.metalRough},
              std::pair{m.emissiveTexture, &desc.emissiveImage}}) {
            if (guid.isNull()) {
                continue;
            }
            auto id = image(renderer, guid);
            if (!id) {
                return std::unexpected(id.error());
            }
            *slot = *id;
        }
        auto id = renderer.addMaterial(desc);
        if (!id) {
            return std::unexpected(id.error());
        }
        materials.push_back(*id);
    }
    Asset asset{.guid = model.guid,
                .name = std::string(Manifest::nameOf(model)),
                .parts = {},
                .boundsMin = cooked->boundsMin,
                .boundsMax = cooked->boundsMax,
                .version = versionOf(model)};
    for (const cooked::Part& part : cooked->parts) {
        const cooked::ManifestEntry* entry = manifest_.find(part.mesh);
        if (entry == nullptr || part.material >= materials.size()) {
            return makeError(
                ErrorCode::InvalidArgument,
                std::format("model {} references a missing mesh or material", asset.name));
        }
        auto meshBytes = readArtifact(*entry, cooked::AssetType::Mesh);
        if (!meshBytes) {
            return std::unexpected(meshBytes.error());
        }
        auto mesh = readCookedMesh(*meshBytes);
        if (!mesh) {
            return std::unexpected(mesh.error());
        }
        auto id = renderer.addMesh(renderer::MeshData{.vertices = mesh->vertices,
                                                      .indices = mesh->indices,
                                                      .meshlets = mesh->meshlets.meshlets,
                                                      .meshletVertices = mesh->meshlets.vertices,
                                                      .meshletTriangles = mesh->meshlets.triangles,
                                                      .name = Manifest::nameOf(*entry)});
        if (!id) {
            return std::unexpected(id.error());
        }
        asset.parts.push_back({.mesh = *id, .material = materials[part.material]});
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
        return std::unexpected(asset.error());
    }
    assets_.push_back(std::move(*asset));
    return static_cast<std::uint32_t>(assets_.size() - 1);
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
    for (const Guid& model : manifest_.dependenciesOf(*entry)) {
        if (auto loaded = load(renderer, model); !loaded) {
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
        return 0U;
    }
    auto manifest = readManifestFile(path);
    if (!manifest) {
        return std::unexpected(manifest.error());
    }
    manifest_ = std::move(*manifest);
    manifestTime_ = *time;
    std::uint32_t reloaded = 0;
    for (Asset& asset : assets_) {
        const cooked::ManifestEntry* entry = manifest_.find(asset.guid);
        if (asset.version == Hash128{} || entry == nullptr || versionOf(*entry) == asset.version) {
            continue; // Procedural, removed from the cook (kept as is), or unchanged.
        }
        auto replacement = upload(renderer, *entry);
        if (!replacement) {
            return std::unexpected(replacement.error());
        }
        logInfo("hot reload: {}", asset.name);
        asset = std::move(*replacement);
        ++reloaded;
    }
    return reloaded;
}

} // namespace kagami::runtime

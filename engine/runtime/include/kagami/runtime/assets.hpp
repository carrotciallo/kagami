// SPDX-License-Identifier: Apache-2.0
#pragma once

// Asset library (docs/data_model.md §4): cooked models addressed by GUID through the cook
// manifest written by kagami_cook, plus procedural meshes generated at runtime. Resident assets
// have a dense index; entities reference them by GUID. reload(), called at a frame boundary,
// re-uploads resident models whose cooked artifacts changed (hot reload).

#include <kagami/animation/animation_set.hpp>
#include <kagami/audio/sound.hpp>
#include <kagami/core/assert.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/core/math.hpp>
#include <kagami/platform/async_reader.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/camera_track.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/manifest.hpp>
#include <kagami/runtime/simulation_library.hpp>
#include <kagami/runtime/sound_assets.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kagami::runtime {

struct CookedMaterial;

struct CookedMesh;

/// CPU triangle list in object space (counter-clockwise front faces).
struct MeshBuffers {
    std::vector<gpu::MeshVertex> vertices;
    std::vector<std::uint32_t> indices;
};

/// The assets that the components of `entity` name.
[[nodiscard]] std::vector<Guid> assetsOf(const Registry& registry, Entity entity);

/// Builds meshlets for `mesh` and uploads it.
[[nodiscard]] Result<renderer::MeshId> uploadMesh(renderer::Renderer& renderer,
                                                  const MeshBuffers& mesh, std::string_view name);

/// Appends an axis-aligned box with outward faces.
void appendBox(MeshBuffers& mesh, const Vec3& min, const Vec3& max);
/// UV sphere centered at the origin.
[[nodiscard]] MeshBuffers makeSphere(float radius, std::uint32_t rings, std::uint32_t segments);
/// Square in the XZ plane facing +Y, centered at the origin.
[[nodiscard]] MeshBuffers makePlane(float size);
/// Equilateral triangular prism standing on the XZ plane: its cross-section in XY has edge `side`
/// with the apex at +Y, extruded `length` along Z around the origin. Faces are flat-shaded.
[[nodiscard]] MeshBuffers makePrism(float side, float length);
/// Unit square in the XY plane facing -Z (rect light proxies scale it to the light size).
[[nodiscard]] MeshBuffers makePanel();

/// Closed room from solid wall slabs; the -Z wall has a window opening.
struct RoomDesc {
    Vec3 interior{6.0F, 3.0F, 8.0F}; ///< Width (X), height (Y), depth (Z); floor at y = 0.
    float wallThickness = 0.2F;
    Vec2 windowSize{2.0F, 1.4F};
    float windowSill = 0.9F; ///< Height of the window's lower edge.
};
[[nodiscard]] MeshBuffers makeRoom(const RoomDesc& desc);

struct AssetPart {
    renderer::MeshId mesh;
    renderer::MaterialId material;
    std::optional<std::uint32_t> skin; ///< Of Asset::animation; none for a rigid part.
};

struct Asset {
    Guid guid;
    std::string name;
    std::vector<AssetPart> parts;
    std::vector<renderer::MaterialId> materials;              ///< Its own, also those of no part.
    std::vector<Hash128> neuralSets;                          ///< Content hashes of bound .ktsnc.
    std::shared_ptr<const animation::AnimationSet> animation; ///< Null when every part is rigid.
    std::optional<std::uint32_t> headSkin; ///< Of `animation`: moves the character's head.
    Vec3 boundsMin;                        ///< Of the rest pose.
    Vec3 boundsMax;
    Hash128 version; ///< Content hashes of a cooked model and its dependencies; zero otherwise.
};

/// A resident IES profile (docs/rendering.md §3.5).
struct LightProfileAsset {
    renderer::ImageId image;
    float peakCandela = 0.0F;
    float solidAngle = 0.0F; ///< Integral of the normalized profile, steradians.
};

/// A resident environment map (docs/rendering.md §4.4).
struct EnvironmentAsset {
    renderer::ImageId image;
    renderer::ImageId table;    ///< renderer::EnvironmentDesc::table.
    float radianceScale = 1.0F; ///< Radiance of the source per unit of the image.
};

/// How far AssetLibrary::preload() is, in assets.
struct LoadProgress {
    std::size_t loaded = 0;
    std::size_t total = 0;
    [[nodiscard]] bool done() const noexcept { return loaded == total; }
};

class AssetLibrary {
public:
    /// An empty library without cooked content (procedural meshes only).
    AssetLibrary() = default;
    /// Reads `<directory>/manifest.bin` (kagami_cook output); nothing is uploaded yet.
    [[nodiscard]] static Result<AssetLibrary> open(std::filesystem::path directory);

    /// Makes a cooked model resident (meshes, textures, materials) and returns its index.
    [[nodiscard]] Result<std::uint32_t> load(renderer::Renderer& renderer, const Guid& model);
    /// Makes a cooked IES profile resident.
    [[nodiscard]] Result<LightProfileAsset> loadLightProfile(renderer::Renderer& renderer,
                                                             const Guid& guid);
    /// Makes a cooked environment map resident, or the new one that reload() published.
    [[nodiscard]] Result<EnvironmentAsset> loadEnvironment(renderer::Renderer& renderer,
                                                           const Guid& guid);
    /// Makes a cooked texture resident by GUID (gobos, particles; materials load theirs with
    /// their model). findImage keeps returning it until reload publishes a changed artifact.
    [[nodiscard]] Result<renderer::ImageId> loadImage(renderer::Renderer& renderer,
                                                      const Guid& guid);
    /// Makes a standalone cooked material (.kmat) and its textures resident, caching by GUID.
    [[nodiscard]] Result<renderer::MaterialId> loadMaterial(renderer::Renderer& renderer,
                                                            const Guid& guid);
    /// Gives a resident standalone material other values, until reload() brings a new artifact:
    /// what an editor shows before it saves.
    [[nodiscard]] Result<void> editMaterial(renderer::Renderer& renderer, const Guid& guid,
                                            const CookedMaterial& material);
    /// The bytes of a cooked asset, for who decodes them (fonts and images of the UI).
    [[nodiscard]] Result<std::vector<std::byte>> read(const Guid& guid,
                                                      cooked::AssetType type) const;
    /// Reads a cooked sound. The library does not keep it.
    [[nodiscard]] Result<std::shared_ptr<const audio::Sound>> loadSound(const Guid& guid) const;
    [[nodiscard]] Result<SoundCue> loadSoundCue(const Guid& guid) const;
    [[nodiscard]] Result<MusicPiece> loadMusic(const Guid& guid) const;
    [[nodiscard]] Result<CameraTrack> loadCameraTrack(const Guid& guid) const;
    /// Reads a cooked scene and makes every model, IES profile and gobo it references resident.
    [[nodiscard]] Result<Registry> loadScene(renderer::Renderer& renderer, const Guid& scene);
    /// Makes what loadScene() would need resident, for as long as `budgetSeconds` and at least one
    /// asset per call: a loading screen calls it every frame until it is done().
    [[nodiscard]] Result<LoadProgress> preload(renderer::Renderer& renderer, const Guid& scene,
                                               double budgetSeconds);
    /// Frame-boundary hot reload: when the manifest changed on disk, re-uploads each resident
    /// model and standalone texture whose artifacts changed, releases any meshes, images and
    /// materials that nothing live references anymore, and returns how many were replaced; on
    /// failure nothing is replaced and staged resources are released, and a manifest that was read
    /// is not tried again until the file is written again.
    [[nodiscard]] Result<std::uint32_t> reload(renderer::Renderer& renderer);

    /// The assets in the manifest that the scene `scene` and the entities `keep` of `registry`
    /// reach, over all dependencies: what is needed after LoadLevel.
    [[nodiscard]] Result<std::set<Guid>> reach(const Guid& scene, const Registry& registry,
                                               std::span<const Entity> keep) const;
    /// Releases every cooked model, IES profile and texture that is not in `keep`;
    /// the GPU memory follows after the frames in flight. An image that a
    /// material of someone else still samples stays until the next call. Changes the indices of the
    /// others.
    void unload(renderer::Renderer& renderer, const std::set<Guid>& keep);

    /// Asset streaming (docs/geometry.md §6): of the models loaded from now on, material textures
    /// register only their mip tail and meshes only their coarse page, and stream() loads the
    /// larger levels and fine pages the renderer asks for. A mesh file is read and checked whole
    /// once, because its indices address GPU memory; a texture's content hash is not checked (its
    /// levels are never read as a whole), its file size is. Emissive meshes, standalone textures
    /// (loadImage) and IES profiles stay fully resident.
    [[nodiscard]] Result<void> enableStreaming();
    /// Frame boundary, after renderFrame: hands finished reads to the renderer and starts reads
    /// for its residency requests. Destroy the library before the renderer: reads in flight
    /// write the renderer's staging memory.
    [[nodiscard]] Result<void> stream(renderer::Renderer& renderer);
    /// Streaming reads started and not yet handed to the renderer.
    [[nodiscard]] std::size_t streamingReads() const noexcept { return reads_.size(); }

    /// Uploads one procedural mesh with one material; its GUID is deriveGuid({}, name).
    [[nodiscard]] Result<std::uint32_t> addMesh(renderer::Renderer& renderer, std::string_view name,
                                                const MeshBuffers& mesh,
                                                const renderer::MaterialDesc& material);

    [[nodiscard]] const Asset& at(std::uint32_t index) const {
        KAGAMI_ASSERT(index < assets_.size(), "asset index out of range");
        return assets_[index];
    }
    /// Resident assets by name or GUID.
    [[nodiscard]] std::optional<std::uint32_t> find(std::string_view name) const;
    [[nodiscard]] std::optional<std::uint32_t> find(const Guid& guid) const;
    [[nodiscard]] std::span<const Asset> assets() const noexcept { return assets_; }
    /// Resident IES profiles, textures and standalone materials by GUID.
    [[nodiscard]] const LightProfileAsset* findLightProfile(const Guid& guid) const;
    [[nodiscard]] std::optional<renderer::ImageId> findImage(const Guid& guid) const;
    [[nodiscard]] std::optional<renderer::MaterialId> findMaterial(const Guid& guid) const;
    /// Content hash of `guid` in the loaded manifest, or nullopt if absent.
    [[nodiscard]] std::optional<Hash128> assetHash(const Guid& guid) const;
    [[nodiscard]] const Manifest& manifest() const noexcept { return manifest_; }

private:
    /// The models, IES profiles and textures that a cooked scene and the scenes among its
    /// dependencies reference, each once.
    [[nodiscard]] Result<std::vector<const cooked::ManifestEntry*>>
    renderDependencies(const Guid& scene) const;
    [[nodiscard]] bool resident(const cooked::ManifestEntry& entry) const;
    [[nodiscard]] Result<void> loadDependency(renderer::Renderer& renderer,
                                              const cooked::ManifestEntry& entry);
    /// Uploads a texture once per content hash; `stream` allows an image with only its mip tail
    /// when streaming is on.
    [[nodiscard]] Result<renderer::ImageId> uploadImage(renderer::Renderer& renderer,
                                                        const Guid& guid, bool stream);
    /// Uploads and GPU-decodes a .ktsnc neural texture set once per content hash.
    [[nodiscard]] Result<std::span<const renderer::ImageId>>
    uploadNeuralTextureSet(renderer::Renderer& renderer, const Guid& guid,
                           Hash128* outHash = nullptr);
    [[nodiscard]] Result<renderer::ImageId> streamImage(renderer::Renderer& renderer,
                                                        platform::AsyncReader& reader,
                                                        const cooked::ManifestEntry& entry);
    /// Reads `destination` at `offset` and waits; completions of other reads are kept for
    /// stream().
    [[nodiscard]] Result<void> readNow(platform::AsyncReader& reader,
                                       platform::AsyncReader::File file, std::uint64_t offset,
                                       std::span<std::byte> destination);
    /// Builds a renderer::MaterialDesc from cooked material data, uploading referenced textures.
    [[nodiscard]] Result<renderer::MaterialDesc> buildMaterialDesc(renderer::Renderer& renderer,
                                                                   const cooked::Material& material,
                                                                   const cooked::ToonMaterial* toon,
                                                                   Hash128* outNeuralSet = nullptr);
    /// Appends to `uploaded`, also when it fails.
    [[nodiscard]] Result<void> uploadMaterials(renderer::Renderer& renderer,
                                               std::span<const cooked::Material> materials,
                                               std::span<const cooked::ToonMaterial> toon,
                                               std::vector<renderer::MaterialId>& uploaded,
                                               std::vector<Hash128>& neuralSets);
    [[nodiscard]] Result<renderer::MeshId>
    loadMesh(renderer::Renderer& renderer, const cooked::ManifestEntry& entry, bool mayEmit);
    /// Registers the coarse page of `mesh`, read from `entry`'s file.
    [[nodiscard]] Result<renderer::MeshId> streamMesh(renderer::Renderer& renderer,
                                                      const cooked::ManifestEntry& entry,
                                                      const CookedMesh& mesh);
    [[nodiscard]] Result<AssetPart> uploadPart(renderer::Renderer& renderer,
                                               const cooked::Part& part,
                                               std::span<const renderer::MaterialId> materials,
                                               std::string_view modelName,
                                               std::span<const cooked::Material> sourceMaterials);
    [[nodiscard]] Result<std::shared_ptr<const animation::AnimationSet>>
    loadAnimation(const Guid& guid) const;
    [[nodiscard]] Result<Asset> upload(renderer::Renderer& renderer,
                                       const cooked::ManifestEntry& model);
    /// Fills `asset`, whose materials are to be removed when it fails.
    [[nodiscard]] Result<void> uploadModel(renderer::Renderer& renderer,
                                           const cooked::ManifestEntry& model, Asset& asset);
    [[nodiscard]] Hash128 versionOf(const cooked::ManifestEntry& model) const;
    /// Releases every mesh and image in the library's caches that no live asset, standalone texture
    /// or renderer material references anymore.
    void releaseUnused(renderer::Renderer& renderer);
    /// Makes `asset` resident and indexes it by GUID (the first asset with a GUID wins).
    std::uint32_t append(Asset asset);

    std::filesystem::path directory_;
    Manifest manifest_;
    std::filesystem::file_time_type manifestTime_; ///< Of the file reload() read last.
    Hash128 manifestHash_;                         ///< Of manifest_.
    std::vector<Asset> assets_;
    std::map<Guid, std::uint32_t> byGuid_; ///< Per-entity lookups every frame.
    struct ImageKey {
        Hash128 content; ///< Hash of the texture artifact.
        /// Registered with its mip tail only. A texture that is also needed whole has two images.
        bool streamed = false;
        friend auto operator<=>(const ImageKey&, const ImageKey&) = default;
    };
    std::map<ImageKey, renderer::ImageId> images_;
    std::map<Hash128, std::vector<renderer::ImageId>> neuralSets_; ///< By .ktsnc content hash.
    struct ResidentMesh {
        renderer::MeshId id;
        bool mayEmit = false;
    };
    std::map<Hash128, ResidentMesh> meshes_; ///< By cooked mesh content hash.
    std::map<Guid, LightProfileAsset> profiles_;
    struct EnvironmentMap {
        Hash128 hash; ///< Content hash of the loaded artifact.
        Guid image;   ///< In `textures_`.
        renderer::ImageId table;
        float radianceScale = 1.0F;
    };
    std::map<Guid, EnvironmentMap> environments_;
    struct Texture {
        Hash128 hash; ///< Content hash of the published artifact.
        renderer::ImageId image;
    };
    std::map<Guid, Texture> textures_; ///< Standalone textures, swapped only by reload.
    struct StandaloneMaterial {
        Hash128 version;   ///< Content hashes of the .kmat and its texture dependencies.
        Hash128 neuralSet; ///< Content hash of its .ktsnc neural texture set, or zero.
        renderer::MaterialId id;
        renderer::MaterialDesc desc; ///< Kept for atomic rollback on reload failure.
    };
    struct StagedMaterial {
        Guid guid;
        Hash128 version;
        Hash128 neuralSet;
        renderer::MaterialDesc desc;
    };
    [[nodiscard]] Result<std::vector<std::pair<Guid, Texture>>>
    stageReloadTextures(renderer::Renderer& renderer);
    [[nodiscard]] Result<std::vector<std::pair<std::size_t, Asset>>>
    stageReloadModels(renderer::Renderer& renderer);
    [[nodiscard]] Result<std::vector<StagedMaterial>>
    stageReloadMaterials(renderer::Renderer& renderer);
    [[nodiscard]] Result<void> applyReloadMaterials(renderer::Renderer& renderer,
                                                    std::span<const StagedMaterial> staged);
    std::map<Guid, StandaloneMaterial> materials_; ///< Standalone .kmat materials.
    std::optional<platform::AsyncReader> reader_;
    /// Opened for each read: an open file per streamed asset would use up the descriptors.
    struct StreamedFile {
        std::filesystem::path path;
        bool failed = false; ///< The last attempt to open it, which was logged.
    };
    struct StreamedImage {
        StreamedFile file;
        std::vector<std::uint64_t> offsets; ///< Of each level in the file, largest first.
    };
    struct StreamedMesh {
        StreamedFile file;
        std::uint64_t offset = 0; ///< Of the fine page.
    };
    std::unordered_map<renderer::ImageId, StreamedImage> streamed_;
    std::unordered_map<renderer::MeshId, StreamedMesh> streamedMeshes_;
    /// Where a request's bytes lie, or nullopt for one of a resource this library did not add.
    struct FileRange {
        StreamedFile* file = nullptr;
        std::uint64_t offset = 0;
    };
    [[nodiscard]] std::optional<FileRange> rangeOf(const renderer::ResidencyRequest& request);
    std::map<platform::AsyncReader::Request, renderer::ResidencyRequest> reads_;
    std::vector<platform::AsyncReader::Completion> completions_;
    std::vector<renderer::ResidencyRequest> scratchRequests_;
};

} // namespace kagami::runtime

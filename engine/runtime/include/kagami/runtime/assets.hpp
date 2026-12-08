// SPDX-License-Identifier: Apache-2.0
#pragma once

// Mirror-0 asset library (docs/prototype.md §3.3): glTF 2.0 binaries parsed at runtime (a
// tracked shortcut until the Phase 5a cooker, §6) and procedural meshes, uploaded to the
// renderer and addressed by a dense asset index that entities reference.

#include <kagami/core/assert.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/math.hpp>
#include <kagami/renderer/renderer.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::runtime {

/// CPU triangle list in object space (counter-clockwise front faces).
struct MeshBuffers {
    std::vector<gpu::MeshVertex> vertices;
    std::vector<std::uint32_t> indices;
};

/// Appends an axis-aligned box with outward faces.
void appendBox(MeshBuffers& mesh, const Vec3& min, const Vec3& max);
/// UV sphere centered at the origin.
[[nodiscard]] MeshBuffers makeSphere(float radius, std::uint32_t rings, std::uint32_t segments);
/// Square in the XZ plane facing +Y, centered at the origin.
[[nodiscard]] MeshBuffers makePlane(float size);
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
};

struct Asset {
    std::string name;
    std::vector<AssetPart> parts;
    Vec3 boundsMin;
    Vec3 boundsMax;
};

/// GUID of a library asset until cooked manifests assign them: derived from its name, as the
/// v1 -> v2 scene migration does (docs/data_model.md §3).
[[nodiscard]] inline Guid assetGuid(std::string_view name) noexcept {
    return deriveGuid(Guid{}, name);
}

class AssetLibrary {
public:
    /// Loads a self-contained glTF binary (.glb, or .gltf with data: URIs). Node transforms are
    /// baked into the vertices; each triangle primitive becomes one part.
    [[nodiscard]] Result<std::uint32_t> loadGltf(renderer::Renderer& renderer,
                                                 std::string_view path);
    [[nodiscard]] Result<std::uint32_t>
    loadGltf(renderer::Renderer& renderer, std::span<const std::byte> file, std::string_view name);
    /// Uploads one procedural mesh with one material.
    [[nodiscard]] Result<std::uint32_t> addMesh(renderer::Renderer& renderer, std::string_view name,
                                                const MeshBuffers& mesh,
                                                const renderer::MaterialDesc& material);

    [[nodiscard]] const Asset& at(std::uint32_t index) const {
        KAGAMI_ASSERT(index < assets_.size(), "asset index out of range");
        return assets_[index];
    }
    [[nodiscard]] std::optional<std::uint32_t> find(std::string_view name) const;
    [[nodiscard]] std::optional<std::uint32_t> find(const Guid& guid) const;
    [[nodiscard]] std::span<const Asset> assets() const noexcept { return assets_; }

private:
    std::vector<Asset> assets_;
};

} // namespace kagami::runtime

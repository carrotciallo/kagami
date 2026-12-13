// SPDX-License-Identifier: Apache-2.0
#pragma once

// glTF 2.0 ingest (self-contained .glb or .gltf with data: URIs) into model parts, materials and
// the embedded images they use. Node transforms are baked into vertices; every triangle
// primitive becomes one part. Sub-asset GUIDs derive from the model GUID (docs/data_model.md §4).

#include "cook_texture.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/runtime/cooked.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct cgltf_data; // NOLINT(readability-identifier-naming): cgltf's C type name.

namespace kagami::cooker {

struct IngestedPart {
    std::vector<gpu::MeshVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::uint32_t material = 0;
    Guid guid;        ///< Mesh sub-asset: deriveGuid(model, name).
    std::string name; ///< "part/<index>".
};

struct IngestedImage {
    std::span<const std::byte> encoded; ///< PNG/JPEG bytes inside the glTF buffers.
    TextureRole role = TextureRole::Color;
    Guid guid;        ///< Texture sub-asset (one per image and role): deriveGuid(model, name).
    std::string name; ///< "image/<index>/<role>".
};

struct CgltfDeleter {
    void operator()(cgltf_data* data) const noexcept;
};

struct IngestedModel {
    std::unique_ptr<cgltf_data, CgltfDeleter> data; ///< Owns the buffers `images` point into.
    std::vector<IngestedPart> parts;
    std::vector<runtime::cooked::Material> materials; ///< Texture fields hold image GUIDs.
    std::vector<std::string> materialNames;           ///< glTF name per material ("" if none).
    /// Imported VRMC_materials_mtoon records, sorted by material.
    std::vector<runtime::cooked::ToonMaterial> toon;
    std::vector<IngestedImage> images;
};

[[nodiscard]] Result<IngestedModel> ingestGltf(std::span<const std::byte> file, const Guid& model);

} // namespace kagami::cooker

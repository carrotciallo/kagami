// SPDX-License-Identifier: Apache-2.0
#pragma once

// glTF 2.0 ingest (self-contained .glb or .gltf with data: URIs) into model parts, materials and
// the embedded images they use. Node transforms are baked into vertices; every triangle
// primitive becomes one part. Skinned and animated parts are in docs/animation.md §3. Sub-asset
// GUIDs derive from the model GUID (docs/data_model.md §4).

#include "clip_options.hpp"
#include "cook_texture.hpp"
#include "ingest_animation.hpp"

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

struct cgltf_data;      // NOLINT(readability-identifier-naming): cgltf's C type name.
struct cgltf_node;      // NOLINT(readability-identifier-naming): cgltf's C type name.
struct cgltf_primitive; // NOLINT(readability-identifier-naming): cgltf's C type name.

namespace kagami::cooker {

/// Checks a glTF primitive topology: true for triangles, error for triangle strips/fans, false
/// (with a warning) for points and lines.
[[nodiscard]] Result<bool> acceptTrianglePrimitive(const cgltf_primitive& primitive,
                                                   std::string_view context);

struct IngestedPart {
    std::vector<gpu::MeshVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::uint32_t material = 0;
    std::vector<gpu::SkinInfluence> influences;    ///< One per vertex of a skinned part.
    std::uint32_t skin = runtime::cooked::kNoSkin; ///< Into IngestedModel::animation.
    Guid guid;                                     ///< Mesh sub-asset: deriveGuid(model, name).
    std::string name;                              ///< "part/<index>".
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
    /// Empty unless a part is skinned.
    animation::AnimationSource animation;
    std::uint32_t headSkin = runtime::cooked::kNoSkin; ///< Into `animation`.
};

/// The nodes reachable from the default scene, or from the only one, in file order.
[[nodiscard]] Result<std::vector<const cgltf_node*>> sceneNodes(const cgltf_data& data);

struct IngestOptions {
    std::string_view skipNodes; ///< Leaves out the nodes whose name starts with it.
    bool animation = true;      ///< Else skins and clips are ignored.
    std::string_view head;      ///< Name of the joint that carries a character's head, if any.
    std::vector<ClipOptions> clips;
    IkOptions ik;
};

[[nodiscard]] Result<IngestedModel> ingestGltf(std::span<const std::byte> file, const Guid& model,
                                               const IngestOptions& options = {});

} // namespace kagami::cooker

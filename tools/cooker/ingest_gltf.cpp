// SPDX-License-Identifier: Apache-2.0
#include "ingest_gltf.hpp"

#include "cook_toon.hpp"
#include "mesh_tangents.hpp"

#include <kagami/core/log.hpp>
#include <kagami/core/math.hpp>

#include <cgltf.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace kagami::cooker {

void CgltfDeleter::operator()(cgltf_data* data) const noexcept {
    cgltf_free(data);
}

Result<bool> acceptTrianglePrimitive(const cgltf_primitive& primitive, std::string_view context) {
    switch (primitive.type) {
    case cgltf_primitive_type_triangles:
        return true;
    case cgltf_primitive_type_triangle_strip:
        return makeError(ErrorCode::Unsupported,
                         std::format("{}: triangle strip primitives are unsupported", context));
    case cgltf_primitive_type_triangle_fan:
        return makeError(ErrorCode::Unsupported,
                         std::format("{}: triangle fan primitives are unsupported", context));
    case cgltf_primitive_type_points:
        logWarn("{}: skipping non-triangle glTF primitive (points)", context);
        return false;
    case cgltf_primitive_type_lines:
    case cgltf_primitive_type_line_loop:
    case cgltf_primitive_type_line_strip:
        logWarn("{}: skipping non-triangle glTF primitive (lines)", context);
        return false;
    case cgltf_primitive_type_invalid:
    case cgltf_primitive_type_max_enum:
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: invalid glTF primitive type", context));
    }
    return makeError(ErrorCode::InvalidArgument,
                     std::format("{}: unknown glTF primitive type", context));
}

namespace {

/// Column-major 4x4 node-to-model matrix with the derived normal transform.
struct NodeTransform {
    std::array<float, 16> m{};
    std::array<float, 9> normal{}; ///< Cofactor matrix (row-major), sign-corrected.
    bool mirrored = false;

    /// The identity: a skinned mesh stays in its own space, as glTF ignores its node's transform.
    NodeTransform()
        : m{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, normal{1, 0, 0, 0, 1, 0, 0, 0, 1} {}

    explicit NodeTransform(const cgltf_node& node) {
        cgltf_node_transform_world(&node, m.data());
        const auto e = [this](std::size_t row, std::size_t col) { return m.at((col * 4) + row); };
        // Cofactors of the upper 3x3 give the inverse transpose up to the determinant.
        const std::array<float, 9> c{
            (e(1, 1) * e(2, 2)) - (e(1, 2) * e(2, 1)), (e(1, 2) * e(2, 0)) - (e(1, 0) * e(2, 2)),
            (e(1, 0) * e(2, 1)) - (e(1, 1) * e(2, 0)), (e(0, 2) * e(2, 1)) - (e(0, 1) * e(2, 2)),
            (e(0, 0) * e(2, 2)) - (e(0, 2) * e(2, 0)), (e(0, 1) * e(2, 0)) - (e(0, 0) * e(2, 1)),
            (e(0, 1) * e(1, 2)) - (e(0, 2) * e(1, 1)), (e(0, 2) * e(1, 0)) - (e(0, 0) * e(1, 2)),
            (e(0, 0) * e(1, 1)) - (e(0, 1) * e(1, 0))};
        const float det = (e(0, 0) * c[0]) + (e(0, 1) * c[1]) + (e(0, 2) * c[2]);
        mirrored = det < 0.0F;
        const float sign = mirrored ? -1.0F : 1.0F;
        for (std::size_t i = 0; i < 9; ++i) {
            normal.at(i) = c.at(i) * sign;
        }
    }

    [[nodiscard]] gpu::Float3 point(const std::array<float, 3>& p) const {
        return {(m[0] * p[0]) + (m[4] * p[1]) + (m[8] * p[2]) + m[12],
                (m[1] * p[0]) + (m[5] * p[1]) + (m[9] * p[2]) + m[13],
                (m[2] * p[0]) + (m[6] * p[1]) + (m[10] * p[2]) + m[14]};
    }
    [[nodiscard]] Vec3 vector(const std::array<float, 3>& v) const {
        return {(m[0] * v[0]) + (m[4] * v[1]) + (m[8] * v[2]),
                (m[1] * v[0]) + (m[5] * v[1]) + (m[9] * v[2]),
                (m[2] * v[0]) + (m[6] * v[1]) + (m[10] * v[2])};
    }
    [[nodiscard]] Vec3 normalVector(const std::array<float, 3>& n) const {
        return normalize(Vec3{(normal[0] * n[0]) + (normal[1] * n[1]) + (normal[2] * n[2]),
                              (normal[3] * n[0]) + (normal[4] * n[1]) + (normal[5] * n[2]),
                              (normal[6] * n[0]) + (normal[7] * n[1]) + (normal[8] * n[2])});
    }
};

[[nodiscard]] Vec3 anyTangent(const Vec3& n) {
    const Vec3 axis = std::abs(n.x) < 0.9F ? Vec3{1.0F, 0.0F, 0.0F} : Vec3{0.0F, 1.0F, 0.0F};
    return normalize(cross(axis, n));
}

[[nodiscard]] Vec3 position(const gpu::MeshVertex& v) {
    return {v.position.x, v.position.y, v.position.z};
}

/// Restores counter-clockwise front faces under a `mirrored` node transform, and drops zero-area
/// triangles: they have no geometric normal, and the renderer's normalize(cross(...)) turns them
/// into NaN ray origins. The area test uses the same float arithmetic.
void finishTriangles(IngestedPart& part, bool mirrored) {
    if (mirrored) {
        for (std::size_t i = 0; i + 2 < part.indices.size(); i += 3) {
            std::swap(part.indices[i + 1], part.indices[i + 2]);
        }
    }
    std::size_t kept = 0;
    for (std::size_t i = 0; i + 2 < part.indices.size(); i += 3) {
        const Vec3 a = position(part.vertices[part.indices[i]]);
        const Vec3 face = cross(position(part.vertices[part.indices[i + 1]]) - a,
                                position(part.vertices[part.indices[i + 2]]) - a);
        if (!(dot(face, face) > 0.0F)) {
            continue;
        }
        for (std::size_t k = 0; k < 3; ++k) {
            part.indices[kept + k] = part.indices[i + k];
        }
        kept += 3;
    }
    part.indices.resize(kept);
}

/// The normals glTF gives a primitive without any: those of its triangles, which then share no
/// vertex. Needs finishTriangles().
void addFlatNormals(IngestedPart& part) {
    std::vector<gpu::MeshVertex> vertices;
    std::vector<gpu::SkinInfluence> influences;
    vertices.reserve(part.indices.size());
    influences.reserve(part.influences.empty() ? 0 : part.indices.size());
    for (std::size_t i = 0; i + 2 < part.indices.size(); i += 3) {
        const std::span<std::uint32_t> corners = std::span(part.indices).subspan(i, 3);
        const Vec3 a = position(part.vertices[corners[0]]);
        const Vec3 normal = normalize(cross(position(part.vertices[corners[1]]) - a,
                                            position(part.vertices[corners[2]]) - a));
        const Vec3 tangent = anyTangent(normal);
        for (std::uint32_t& corner : corners) {
            gpu::MeshVertex vertex = part.vertices[corner];
            vertex.normal = {normal.x, normal.y, normal.z};
            vertex.tangent = {tangent.x, tangent.y, tangent.z, 1.0F};
            if (!part.influences.empty()) {
                influences.push_back(part.influences[corner]);
            }
            corner = static_cast<std::uint32_t>(vertices.size());
            vertices.push_back(vertex);
        }
    }
    part.vertices = std::move(vertices);
    part.influences = std::move(influences);
}

void addTangents(IngestedPart& part) {
    const std::vector<std::uint32_t> split = generateTangents(part.vertices, part.indices);
    if (part.influences.empty()) {
        return;
    }
    for (const std::uint32_t source : split) {
        part.influences.push_back(part.influences[source]);
    }
}

[[nodiscard]] const cgltf_accessor* attribute(const cgltf_primitive& primitive,
                                              cgltf_attribute_type type) {
    for (const cgltf_attribute& a : std::span(primitive.attributes, primitive.attributes_count)) {
        if (a.type == type && a.index == 0) {
            return a.data;
        }
    }
    return nullptr;
}

[[nodiscard]] std::string_view roleName(TextureRole role) {
    switch (role) {
    case TextureRole::Color:
        return "srgb";
    case TextureRole::Data:
        return "linear";
    case TextureRole::Hdr:
        return "hdr";
    }
    return {};
}

[[nodiscard]] runtime::cooked::AlphaMode alphaMode(cgltf_alpha_mode mode) {
    switch (mode) {
    case cgltf_alpha_mode_mask:
        return runtime::cooked::AlphaMode::Mask;
    case cgltf_alpha_mode_blend:
        return runtime::cooked::AlphaMode::Blend;
    case cgltf_alpha_mode_opaque:
    case cgltf_alpha_mode_max_enum: // Never produced by the parser.
        return runtime::cooked::AlphaMode::Opaque;
    }
    return runtime::cooked::AlphaMode::Opaque;
}

/// Extensions the cooker understands (or that cgltf decodes transparently). A file that
/// requires any other extension cannot be shown correctly and is rejected.
constexpr std::array<std::string_view, 12> kSupportedRequiredExtensions{
    "KHR_materials_emissive_strength",
    "KHR_materials_specular",
    "KHR_materials_ior",
    "KHR_materials_transmission",
    "KHR_materials_volume",
    "KHR_materials_dispersion",
    "KHR_materials_clearcoat",
    "KHR_materials_sheen",
    "KHR_materials_anisotropy",
    "KHR_materials_iridescence",
    "KHR_materials_diffuse_transmission",
    "KHR_mesh_quantization"};

/// A texture slot of a cooked material: its glTF view, its GUID field and its color encoding.
struct TextureSlot {
    const cgltf_texture_view* view;
    Guid* guid;
    TextureRole role;
};

class Ingest {
public:
    Ingest(const cgltf_data& data, const Guid& model, const IngestOptions& options,
           IngestedModel& out)
        : data_(&data), model_(model), options_(&options), out_(&out) {}

    [[nodiscard]] Result<void> addNode(const cgltf_node& node) {
        if (node.mesh == nullptr) {
            return {};
        }
        const bool skinned = options_->animation && node.skin != nullptr;
        const NodeTransform transform = skinned ? NodeTransform() : NodeTransform(node);
        const std::string context = node.name != nullptr
                                        ? std::format("node {}", node.name)
                                        : std::format("node {}", cgltf_node_index(data_, &node));
        for (const cgltf_primitive& primitive :
             std::span(node.mesh->primitives, node.mesh->primitives_count)) {
            const auto accepted = acceptTrianglePrimitive(primitive, context);
            if (!accepted) {
                return std::unexpected(accepted.error());
            }
            if (!*accepted) {
                continue;
            }
            const std::size_t parts = out_->parts.size();
            if (auto part = primitivePart(primitive, transform, skinned ? node.skin : nullptr);
                !part) {
                return part;
            }
            if (out_->parts.size() == parts || !options_->animation) {
                continue;
            }
            IngestedPart& part = out_->parts.back();
            part.skin = skinned ? static_cast<std::uint32_t>(cgltf_skin_index(data_, node.skin))
                                : rig_.rigidSkins[cgltf_node_index(data_, &node)];
            if (!skinned && part.skin != runtime::cooked::kNoSkin) {
                part.influences.assign(part.vertices.size(), rigidInfluence());
            }
        }
        return {};
    }

    [[nodiscard]] Result<void> run() {
        for (const char* name :
             std::span(data_->extensions_required, data_->extensions_required_count)) {
            if (!std::ranges::contains(kSupportedRequiredExtensions, std::string_view(name))) {
                return makeError(ErrorCode::Unsupported,
                                 std::format("glTF requires unsupported extension {}", name));
            }
        }
        const auto nodes = sceneNodes(*data_);
        if (!nodes) {
            return std::unexpected(nodes.error());
        }
        if (options_->animation) {
            auto rig = ingestRig(*data_, options_->head, options_->clips, options_->ik);
            if (!rig) {
                return std::unexpected(rig.error());
            }
            rig_ = std::move(*rig);
        }
        const std::string_view skipNodes = options_->skipNodes;
        for (const cgltf_node* node : *nodes) {
            const std::string_view name = node->name != nullptr ? node->name : "";
            if (!skipNodes.empty() && name.starts_with(skipNodes)) {
                continue;
            }
            if (auto added = addNode(*node); !added) {
                return added;
            }
        }
        if (out_->parts.empty()) {
            return makeError(ErrorCode::InvalidArgument, "glTF has no triangle meshes");
        }
        if (std::ranges::any_of(out_->parts, [](const IngestedPart& part) {
                return part.skin != runtime::cooked::kNoSkin;
            })) {
            out_->animation = std::move(rig_.source);
            out_->headSkin = rig_.headSkin;
        } else if (!options_->head.empty()) {
            return makeError(ErrorCode::InvalidArgument, "head: the model has no animated part");
        } else if (!options_->clips.empty()) {
            return makeError(ErrorCode::InvalidArgument, "clips: the model has no animated part");
        } else if (!options_->ik.chains.empty()) {
            return makeError(ErrorCode::InvalidArgument, "ik: the model has no animated part");
        }
        return {};
    }

private:
    [[nodiscard]] Result<void> primitivePart(const cgltf_primitive& primitive,
                                             const NodeTransform& transform,
                                             const cgltf_skin* skin) {
        const cgltf_accessor* positions = attribute(primitive, cgltf_attribute_type_position);
        const cgltf_accessor* normals = attribute(primitive, cgltf_attribute_type_normal);
        if (positions == nullptr) {
            return makeError(ErrorCode::Unsupported, "glTF primitive without POSITION");
        }
        // Tangents without normals are to be ignored.
        const cgltf_accessor* tangents =
            normals != nullptr ? attribute(primitive, cgltf_attribute_type_tangent) : nullptr;
        const cgltf_accessor* uvs = attribute(primitive, cgltf_attribute_type_texcoord);
        if ((normals != nullptr && normals->count < positions->count) ||
            (tangents != nullptr && tangents->count < positions->count) ||
            (uvs != nullptr && uvs->count < positions->count)) {
            return makeError(ErrorCode::InvalidArgument,
                             "glTF attribute count smaller than POSITION");
        }
        IngestedPart part;
        if (skin != nullptr) {
            auto influences = ingestInfluences(primitive, *skin);
            if (!influences) {
                return std::unexpected(influences.error());
            }
            part.influences = std::move(*influences);
        }
        part.vertices.resize(positions->count);
        for (cgltf_size i = 0; i < positions->count; ++i) {
            std::array<float, 3> p{};
            std::array<float, 3> n{0.0F, 0.0F, 1.0F};
            std::array<float, 4> t{0.0F, 0.0F, 0.0F, 1.0F};
            std::array<float, 2> uv{};
            cgltf_accessor_read_float(positions, i, p.data(), p.size());
            if (normals != nullptr) {
                cgltf_accessor_read_float(normals, i, n.data(), n.size());
            }
            if (uvs != nullptr) {
                cgltf_accessor_read_float(uvs, i, uv.data(), uv.size());
            }
            const Vec3 normal = transform.normalVector(n);
            Vec3 tangent = anyTangent(normal);
            if (tangents != nullptr) {
                cgltf_accessor_read_float(tangents, i, t.data(), t.size());
                tangent = normalize(transform.vector({t[0], t[1], t[2]}));
            }
            const float handedness = (t[3] < 0.0F) != transform.mirrored ? -1.0F : 1.0F;
            part.vertices[i] =
                gpu::MeshVertex{.position = transform.point(p),
                                .normal = {normal.x, normal.y, normal.z},
                                .tangent = {tangent.x, tangent.y, tangent.z, handedness},
                                .uv = {uv[0], uv[1]}};
        }
        if (auto read = readIndices(primitive, part); !read) {
            return read;
        }
        finishTriangles(part, transform.mirrored);
        if (part.indices.empty()) {
            return {}; // Nothing visible; the primitive contributes no part.
        }
        if (normals == nullptr) {
            addFlatNormals(part);
        }
        if (tangents == nullptr && uvs != nullptr) {
            addTangents(part);
        }
        auto material = materialFor(primitive.material);
        if (!material) {
            return std::unexpected(material.error());
        }
        part.material = *material;
        part.name = std::format("part/{}", out_->parts.size());
        part.guid = deriveGuid(model_, part.name);
        out_->parts.push_back(std::move(part));
        return {};
    }

    /// The triangle list of `primitive` into the vertices of `part`.
    [[nodiscard]] static Result<void> readIndices(const cgltf_primitive& primitive,
                                                  IngestedPart& part) {
        const cgltf_size indexCount =
            primitive.indices != nullptr ? primitive.indices->count : part.vertices.size();
        if (indexCount == 0 || indexCount % 3 != 0) {
            return makeError(ErrorCode::InvalidArgument, "glTF primitive is not a triangle list");
        }
        part.indices.resize(indexCount);
        for (cgltf_size i = 0; i < indexCount; ++i) {
            const cgltf_size index =
                primitive.indices != nullptr ? cgltf_accessor_read_index(primitive.indices, i) : i;
            if (index >= part.vertices.size()) {
                return makeError(ErrorCode::InvalidArgument, "glTF index out of range");
            }
            part.indices[i] = static_cast<std::uint32_t>(index);
        }
        return {};
    }

    [[nodiscard]] Result<std::uint32_t> materialFor(const cgltf_material* source) {
        if (const auto it = materials_.find(source); it != materials_.end()) {
            return it->second;
        }
        runtime::cooked::Material material;
        if (source != nullptr) {
            if (auto filled = fill(*source, material); !filled) {
                return std::unexpected(filled.error());
            }
        }
        const auto index = static_cast<std::uint32_t>(out_->materials.size());
        out_->materials.push_back(material);
        out_->materialNames.emplace_back(source != nullptr && source->name != nullptr ? source->name
                                                                                      : "");
        materials_.emplace(source, index);
        if (source != nullptr) {
            if (auto toon = mtoon(*source, index); !toon) {
                return std::unexpected(toon.error());
            }
        }
        return index;
    }

    /// The material's VRMC_materials_mtoon extension, if any, as a Generic toon record.
    [[nodiscard]] Result<void> mtoon(const cgltf_material& source, std::uint32_t index) {
        const std::span extensions(source.extensions, source.extensions_count);
        const auto extension = std::ranges::find_if(extensions, [](const cgltf_extension& e) {
            return std::string_view(e.name) == "VRMC_materials_mtoon";
        });
        if (extension == extensions.end()) {
            return {};
        }
        auto parsed = parseMToon(extension->data, index);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        runtime::cooked::ToonMaterial& toon = parsed->toon;
        const std::array<std::tuple<const std::optional<MToonTexture>&, Guid&, TextureRole>, 3>
            textures{{{parsed->shadeMultiply, toon.shadeMultiplyTexture, TextureRole::Color},
                      {parsed->shadingShift, toon.shadingShiftTexture, TextureRole::Data},
                      {parsed->rimMultiply, toon.rimMultiplyTexture, TextureRole::Color}}};
        for (const auto& [info, guid, role] : textures) {
            if (!info) {
                continue;
            }
            if (info->index >= data_->textures_count) {
                return makeError(ErrorCode::InvalidArgument,
                                 std::format("VRMC_materials_mtoon names texture {} of {}",
                                             info->index, data_->textures_count));
            }
            cgltf_texture_view view{};
            view.texture = &std::span(data_->textures, data_->textures_count)[info->index];
            view.texcoord = static_cast<cgltf_int>(info->texcoord);
            auto texture = image(view, role);
            if (!texture) {
                return std::unexpected(texture.error());
            }
            guid = *texture;
        }
        out_->toon.push_back(toon);
        return {};
    }

    [[nodiscard]] Result<void> fill(const cgltf_material& source,
                                    runtime::cooked::Material& material) {
        const float strength =
            source.has_emissive_strength != 0 ? source.emissive_strength.emissive_strength : 1.0F;
        material.emissive = {source.emissive_factor[0] * strength,
                             source.emissive_factor[1] * strength,
                             source.emissive_factor[2] * strength};
        if (source.has_pbr_metallic_roughness != 0) {
            const cgltf_pbr_metallic_roughness& pbr = source.pbr_metallic_roughness;
            material.baseColorFactor = {pbr.base_color_factor[0], pbr.base_color_factor[1],
                                        pbr.base_color_factor[2], pbr.base_color_factor[3]};
            material.metallic = pbr.metallic_factor;
            material.roughness = pbr.roughness_factor;
        }
        if (source.has_specular != 0) {
            material.specular = source.specular.specular_factor;
            material.specularColor = {source.specular.specular_color_factor[0],
                                      source.specular.specular_color_factor[1],
                                      source.specular.specular_color_factor[2]};
        }
        material.normalScale = source.normal_texture.scale;
        material.alphaMode = alphaMode(source.alpha_mode);
        material.alphaCutoff = source.alpha_cutoff;
        material.doubleSided = source.double_sided != 0 ? 1U : 0U;
        if (source.has_ior != 0) {
            material.ior = source.ior.ior;
        }
        if (source.has_transmission != 0) {
            material.transmission = source.transmission.transmission_factor;
        }
        if (source.has_volume != 0) {
            const cgltf_volume& volume = source.volume;
            material.thickness = volume.thickness_factor;
            // glTF's default distance is +infinity; 0 encodes it (no absorption).
            material.attenuationDistance =
                std::isfinite(volume.attenuation_distance) ? volume.attenuation_distance : 0.0F;
            material.attenuationColor = {volume.attenuation_color[0], volume.attenuation_color[1],
                                         volume.attenuation_color[2]};
        }
        if (source.has_dispersion != 0) {
            material.dispersion = source.dispersion.dispersion;
        }
        fillLayers(source, material);
        for (const TextureSlot& slot : textureSlots(source, material)) {
            if (slot.view == nullptr) {
                continue;
            }
            auto guid = image(*slot.view, slot.role);
            if (!guid) {
                return std::unexpected(guid.error());
            }
            *slot.guid = *guid;
        }
        return {};
    }

    /// The factors of the layered-lobe extensions (docs/rendering.md §3.1); cgltf fills each
    /// extension's glTF defaults before parsing it.
    static void fillLayers(const cgltf_material& source, runtime::cooked::Material& material) {
        if (source.has_clearcoat != 0) {
            material.clearcoat = source.clearcoat.clearcoat_factor;
            material.clearcoatRoughness = source.clearcoat.clearcoat_roughness_factor;
            const cgltf_texture_view& normal = source.clearcoat.clearcoat_normal_texture;
            if (normal.texture != nullptr) {
                material.clearcoatNormalScale = normal.scale;
            }
        }
        if (source.has_sheen != 0) {
            const cgltf_sheen& sheen = source.sheen;
            material.sheenColor = {sheen.sheen_color_factor[0], sheen.sheen_color_factor[1],
                                   sheen.sheen_color_factor[2]};
            material.sheenRoughness = sheen.sheen_roughness_factor;
        }
        if (source.has_anisotropy != 0) {
            material.anisotropyStrength = source.anisotropy.anisotropy_strength;
            material.anisotropyRotation = source.anisotropy.anisotropy_rotation;
        }
        if (source.has_iridescence != 0) {
            const cgltf_iridescence& film = source.iridescence;
            material.iridescence = film.iridescence_factor;
            material.iridescenceIor = film.iridescence_ior;
            material.iridescenceThicknessMin = film.iridescence_thickness_min;
            material.iridescenceThicknessMax = film.iridescence_thickness_max;
        }
        if (source.has_diffuse_transmission != 0) {
            const cgltf_diffuse_transmission& dt = source.diffuse_transmission;
            material.diffuseTransmission = dt.diffuse_transmission_factor;
            material.diffuseTransmissionColor = {dt.diffuse_transmission_color_factor[0],
                                                 dt.diffuse_transmission_color_factor[1],
                                                 dt.diffuse_transmission_color_factor[2]};
        }
    }

    /// Every texture slot of `material`; a slot whose extension `source` lacks has no view.
    static std::array<TextureSlot, 16> textureSlots(const cgltf_material& source,
                                                    runtime::cooked::Material& material) {
        const auto when = [](cgltf_bool present, const cgltf_texture_view& view) {
            return present != 0 ? &view : nullptr;
        };
        const cgltf_pbr_metallic_roughness& pbr = source.pbr_metallic_roughness;
        return {{
            {&pbr.base_color_texture, &material.baseColor, TextureRole::Color},
            {when(source.has_pbr_metallic_roughness, pbr.metallic_roughness_texture),
             &material.metalRough, TextureRole::Data},
            {&source.normal_texture, &material.normal, TextureRole::Data},
            {&source.emissive_texture, &material.emissiveTexture, TextureRole::Color},
            {&source.transmission.transmission_texture, &material.transmissionTexture,
             TextureRole::Data},
            {&source.volume.thickness_texture, &material.thicknessTexture, TextureRole::Data},
            {when(source.has_clearcoat, source.clearcoat.clearcoat_texture),
             &material.clearcoatTexture, TextureRole::Data},
            {when(source.has_clearcoat, source.clearcoat.clearcoat_roughness_texture),
             &material.clearcoatRoughnessTexture, TextureRole::Data},
            {when(source.has_clearcoat, source.clearcoat.clearcoat_normal_texture),
             &material.clearcoatNormalTexture, TextureRole::Data},
            {when(source.has_sheen, source.sheen.sheen_color_texture), &material.sheenColorTexture,
             TextureRole::Color},
            {when(source.has_sheen, source.sheen.sheen_roughness_texture),
             &material.sheenRoughnessTexture, TextureRole::Data},
            {when(source.has_anisotropy, source.anisotropy.anisotropy_texture),
             &material.anisotropyTexture, TextureRole::Data},
            {when(source.has_iridescence, source.iridescence.iridescence_texture),
             &material.iridescenceTexture, TextureRole::Data},
            {when(source.has_iridescence, source.iridescence.iridescence_thickness_texture),
             &material.iridescenceThicknessTexture, TextureRole::Data},
            {when(source.has_diffuse_transmission,
                  source.diffuse_transmission.diffuse_transmission_texture),
             &material.diffuseTransmissionTexture, TextureRole::Data},
            {when(source.has_diffuse_transmission,
                  source.diffuse_transmission.diffuse_transmission_color_texture),
             &material.diffuseTransmissionColorTexture, TextureRole::Color},
        }};
    }

    /// One texture sub-asset per (image, role); absent textures map to the null GUID.
    [[nodiscard]] Result<Guid> image(const cgltf_texture_view& view, TextureRole role) {
        if (view.texture == nullptr || view.texture->image == nullptr) {
            return Guid{};
        }
        if (view.texcoord != 0) { // Meshes cook UV set 0 only; never substitute it.
            return makeError(ErrorCode::Unsupported,
                             std::format("glTF texture uses TEXCOORD_{}; only TEXCOORD_0 is "
                                         "supported",
                                         view.texcoord));
        }
        const cgltf_image* source = view.texture->image;
        const cgltf_size index = cgltf_image_index(data_, source);
        std::string name = std::format("image/{}/{}", index, roleName(role));
        const Guid guid = deriveGuid(model_, name);
        if (std::ranges::any_of(out_->images,
                                [&](const IngestedImage& i) { return i.guid == guid; })) {
            return guid;
        }
        if (source->buffer_view == nullptr) {
            return makeError(ErrorCode::Unsupported, "glTF image is not embedded");
        }
        const std::uint8_t* data = cgltf_buffer_view_data(source->buffer_view);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): cgltf bytes are uint8_t.
        const auto* bytes = reinterpret_cast<const std::byte*>(data);
        if (bytes == nullptr || source->buffer_view->size == 0) {
            return makeError(ErrorCode::InvalidArgument, "glTF image buffer view is empty");
        }
        out_->images.push_back(IngestedImage{.encoded = std::span(bytes, source->buffer_view->size),
                                             .role = role,
                                             .guid = guid,
                                             .name = std::move(name)});
        return guid;
    }

    const cgltf_data* data_;
    Guid model_;
    const IngestOptions* options_;
    Rig rig_;
    IngestedModel* out_;
    std::map<const cgltf_material*, std::uint32_t> materials_;
};

} // namespace

Result<std::vector<const cgltf_node*>> sceneNodes(const cgltf_data& data) {
    // The default scene, or the only one; a file with several and no default is ambiguous.
    const cgltf_scene* scene = data.scene;
    if (scene == nullptr && data.scenes_count > 1) {
        return makeError(ErrorCode::Unsupported, "glTF has several scenes and no default scene");
    }
    if (scene == nullptr && data.scenes_count == 1) {
        scene = data.scenes;
    }
    if (scene == nullptr) {
        return makeError(ErrorCode::InvalidArgument, "glTF has no scene");
    }
    // Nodes reachable from the scene, cooked in node order (part GUIDs follow that order).
    std::vector<bool> reachable(data.nodes_count);
    const std::span roots(scene->nodes, scene->nodes_count);
    std::vector<const cgltf_node*> pending(roots.begin(), roots.end());
    while (!pending.empty()) {
        const cgltf_node* node = pending.back();
        pending.pop_back();
        reachable[cgltf_node_index(&data, node)] = true;
        const std::span children(node->children, node->children_count);
        pending.insert(pending.end(), children.begin(), children.end());
    }
    std::vector<const cgltf_node*> out;
    for (const cgltf_node& node : std::span(data.nodes, data.nodes_count)) {
        if (reachable[cgltf_node_index(&data, &node)]) {
            out.push_back(&node);
        }
    }
    return out;
}

Result<IngestedModel> ingestGltf(std::span<const std::byte> file, const Guid& model,
                                 const IngestOptions& ingestOptions) {
    const cgltf_options options{};
    cgltf_data* raw = nullptr;
    if (cgltf_parse(&options, file.data(), file.size(), &raw) != cgltf_result_success) {
        return makeError(ErrorCode::InvalidArgument, "glTF parse failed");
    }
    IngestedModel out;
    out.data.reset(raw);
    for (const cgltf_buffer& buffer : std::span(raw->buffers, raw->buffers_count)) {
        if (buffer.uri != nullptr && std::strncmp(buffer.uri, "data:", 5) != 0) {
            return makeError(ErrorCode::Unsupported, "glTF with external buffers is unsupported");
        }
    }
    if (cgltf_load_buffers(&options, raw, nullptr) != cgltf_result_success ||
        cgltf_validate(raw) != cgltf_result_success) {
        return makeError(ErrorCode::InvalidArgument, "glTF buffers invalid");
    }
    if (auto ingested = Ingest(*raw, model, ingestOptions, out).run(); !ingested) {
        return std::unexpected(ingested.error());
    }
    return out;
}

} // namespace kagami::cooker

// SPDX-License-Identifier: Apache-2.0
#include "ingest_gltf.hpp"

#include <kagami/core/math.hpp>

#include <cgltf.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <utility>

namespace kagami::cooker {

void CgltfDeleter::operator()(cgltf_data* data) const noexcept {
    cgltf_free(data);
}

namespace {

/// Column-major 4x4 node-to-model matrix with the derived normal transform.
struct NodeTransform {
    std::array<float, 16> m{};
    std::array<float, 9> normal{}; ///< Cofactor matrix (row-major), sign-corrected.
    bool mirrored = false;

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

class Ingest {
public:
    Ingest(const cgltf_data& data, const Guid& model, IngestedModel& out)
        : data_(&data), model_(model), out_(&out) {}

    [[nodiscard]] Result<void> run() {
        for (const cgltf_node& node : std::span(data_->nodes, data_->nodes_count)) {
            if (node.mesh == nullptr) {
                continue;
            }
            const NodeTransform transform(node);
            for (const cgltf_primitive& primitive :
                 std::span(node.mesh->primitives, node.mesh->primitives_count)) {
                if (primitive.type != cgltf_primitive_type_triangles) {
                    continue;
                }
                if (auto part = primitivePart(primitive, transform); !part) {
                    return part;
                }
            }
        }
        if (out_->parts.empty()) {
            return makeError(ErrorCode::InvalidArgument, "glTF has no triangle meshes");
        }
        return {};
    }

private:
    [[nodiscard]] Result<void> primitivePart(const cgltf_primitive& primitive,
                                             const NodeTransform& transform) {
        const cgltf_accessor* positions = attribute(primitive, cgltf_attribute_type_position);
        const cgltf_accessor* normals = attribute(primitive, cgltf_attribute_type_normal);
        if (positions == nullptr || normals == nullptr) {
            return makeError(ErrorCode::Unsupported, "glTF primitive without POSITION/NORMAL");
        }
        const cgltf_accessor* tangents = attribute(primitive, cgltf_attribute_type_tangent);
        const cgltf_accessor* uvs = attribute(primitive, cgltf_attribute_type_texcoord);
        if (normals->count < positions->count ||
            (tangents != nullptr && tangents->count < positions->count) ||
            (uvs != nullptr && uvs->count < positions->count)) {
            return makeError(ErrorCode::InvalidArgument,
                             "glTF attribute count smaller than POSITION");
        }
        IngestedPart part;
        part.vertices.resize(positions->count);
        for (cgltf_size i = 0; i < positions->count; ++i) {
            std::array<float, 3> p{};
            std::array<float, 3> n{};
            std::array<float, 4> t{0.0F, 0.0F, 0.0F, 1.0F};
            std::array<float, 2> uv{};
            cgltf_accessor_read_float(positions, i, p.data(), p.size());
            cgltf_accessor_read_float(normals, i, n.data(), n.size());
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
        const cgltf_size indexCount =
            primitive.indices != nullptr ? primitive.indices->count : positions->count;
        if (indexCount == 0 || indexCount % 3 != 0) {
            return makeError(ErrorCode::InvalidArgument, "glTF primitive is not a triangle list");
        }
        part.indices.resize(indexCount);
        for (cgltf_size i = 0; i < indexCount; ++i) {
            const cgltf_size index =
                primitive.indices != nullptr ? cgltf_accessor_read_index(primitive.indices, i) : i;
            if (index >= positions->count) {
                return makeError(ErrorCode::InvalidArgument, "glTF index out of range");
            }
            part.indices[i] = static_cast<std::uint32_t>(index);
        }
        if (transform.mirrored) { // Keep counter-clockwise front faces.
            for (std::size_t i = 0; i + 2 < part.indices.size(); i += 3) {
                std::swap(part.indices[i + 1], part.indices[i + 2]);
            }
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
        materials_.emplace(source, index);
        return index;
    }

    [[nodiscard]] Result<void> fill(const cgltf_material& source,
                                    runtime::cooked::Material& material) {
        const float strength =
            source.has_emissive_strength != 0 ? source.emissive_strength.emissive_strength : 1.0F;
        material.emissive = {source.emissive_factor[0] * strength,
                             source.emissive_factor[1] * strength,
                             source.emissive_factor[2] * strength};
        const std::array<std::pair<const cgltf_texture_view*, Guid*>, 4> views{{
            {&source.pbr_metallic_roughness.base_color_texture, &material.baseColor},
            {&source.pbr_metallic_roughness.metallic_roughness_texture, &material.metalRough},
            {&source.normal_texture, &material.normal},
            {&source.emissive_texture, &material.emissiveTexture},
        }};
        if (source.has_pbr_metallic_roughness != 0) {
            const cgltf_pbr_metallic_roughness& pbr = source.pbr_metallic_roughness;
            material.baseColorFactor = {pbr.base_color_factor[0], pbr.base_color_factor[1],
                                        pbr.base_color_factor[2], pbr.base_color_factor[3]};
            material.metallic = pbr.metallic_factor;
            material.roughness = pbr.roughness_factor;
        }
        if (source.has_specular != 0) {
            material.specular = source.specular.specular_factor;
        }
        material.normalScale = source.normal_texture.scale;
        for (std::size_t i = 0; i < views.size(); ++i) {
            const bool metalRough = i == 1;
            if (metalRough && source.has_pbr_metallic_roughness == 0) {
                continue;
            }
            const TextureRole role = (i == 0 || i == 3) ? TextureRole::Color : TextureRole::Data;
            auto guid = image(*views.at(i).first, role);
            if (!guid) {
                return std::unexpected(guid.error());
            }
            *views.at(i).second = *guid;
        }
        return {};
    }

    /// One texture sub-asset per (image, role); absent textures map to the null GUID.
    [[nodiscard]] Result<Guid> image(const cgltf_texture_view& view, TextureRole role) {
        if (view.texture == nullptr || view.texture->image == nullptr) {
            return Guid{};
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
    IngestedModel* out_;
    std::map<const cgltf_material*, std::uint32_t> materials_;
};

} // namespace

Result<IngestedModel> ingestGltf(std::span<const std::byte> file, const Guid& model) {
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
    if (auto ingested = Ingest(*raw, model, out).run(); !ingested) {
        return std::unexpected(ingested.error());
    }
    return out;
}

} // namespace kagami::cooker

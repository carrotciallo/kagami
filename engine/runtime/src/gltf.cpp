// SPDX-License-Identifier: Apache-2.0
// glTF 2.0 runtime loading through cgltf (docs/prototype.md §6 shortcut until the Phase 5a
// cooker). Supports self-contained files: GLB or embedded data: URIs.
#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>

#include <cgltf.h>
#include <stb_image.h>

#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>

namespace kagami::runtime {
namespace {

struct CgltfDeleter {
    void operator()(cgltf_data* data) const noexcept { cgltf_free(data); }
};
using CgltfData = std::unique_ptr<cgltf_data, CgltfDeleter>;

struct StbiDeleter {
    void operator()(stbi_uc* pixels) const noexcept { stbi_image_free(pixels); }
};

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

class Loader {
public:
    Loader(renderer::Renderer& renderer, const cgltf_data& data, std::string_view name)
        : renderer_(&renderer), data_(&data), name_(name) {}

    [[nodiscard]] Result<Asset> load() {
        constexpr float kInf = std::numeric_limits<float>::infinity();
        Asset asset{.name = std::string(name_),
                    .boundsMin = {kInf, kInf, kInf},
                    .boundsMax = {-kInf, -kInf, -kInf}};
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
                auto part = loadPrimitive(primitive, transform, asset);
                if (!part) {
                    return std::unexpected(part.error());
                }
                asset.parts.push_back(*part);
            }
        }
        if (asset.parts.empty()) {
            return makeError(ErrorCode::InvalidArgument,
                             "glTF has no triangle meshes: " + asset.name);
        }
        return asset;
    }

private:
    [[nodiscard]] Result<AssetPart> loadPrimitive(const cgltf_primitive& primitive,
                                                  const NodeTransform& transform, Asset& asset) {
        const cgltf_accessor* positions = attribute(primitive, cgltf_attribute_type_position);
        const cgltf_accessor* normals = attribute(primitive, cgltf_attribute_type_normal);
        if (positions == nullptr || normals == nullptr) {
            return makeError(ErrorCode::Unsupported,
                             "glTF primitive without POSITION/NORMAL: " + asset.name);
        }
        const cgltf_accessor* tangents = attribute(primitive, cgltf_attribute_type_tangent);
        const cgltf_accessor* uvs = attribute(primitive, cgltf_attribute_type_texcoord);
        if (normals->count < positions->count ||
            (tangents != nullptr && tangents->count < positions->count) ||
            (uvs != nullptr && uvs->count < positions->count)) {
            return makeError(ErrorCode::InvalidArgument,
                             "glTF attribute count smaller than POSITION: " + asset.name);
        }

        MeshBuffers mesh;
        mesh.vertices.resize(positions->count);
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
            gpu::MeshVertex& v = mesh.vertices[i];
            v.position = transform.point(p);
            v.normal = {normal.x, normal.y, normal.z};
            v.tangent = {tangent.x, tangent.y, tangent.z, handedness};
            v.uv = {uv[0], uv[1]};
            asset.boundsMin = Vec3{std::min(asset.boundsMin.x, v.position.x),
                                   std::min(asset.boundsMin.y, v.position.y),
                                   std::min(asset.boundsMin.z, v.position.z)};
            asset.boundsMax = Vec3{std::max(asset.boundsMax.x, v.position.x),
                                   std::max(asset.boundsMax.y, v.position.y),
                                   std::max(asset.boundsMax.z, v.position.z)};
        }
        const cgltf_size indexCount =
            primitive.indices != nullptr ? primitive.indices->count : positions->count;
        mesh.indices.resize(indexCount);
        for (cgltf_size i = 0; i < indexCount; ++i) {
            mesh.indices[i] =
                primitive.indices != nullptr
                    ? static_cast<std::uint32_t>(cgltf_accessor_read_index(primitive.indices, i))
                    : static_cast<std::uint32_t>(i);
        }
        if (transform.mirrored) { // Keep counter-clockwise front faces.
            for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
                std::swap(mesh.indices[i + 1], mesh.indices[i + 2]);
            }
        }

        auto meshId = renderer_->addMesh(
            renderer::MeshData{.vertices = mesh.vertices, .indices = mesh.indices, .name = name_});
        if (!meshId) {
            return std::unexpected(meshId.error());
        }
        auto material = materialFor(primitive.material);
        if (!material) {
            return std::unexpected(material.error());
        }
        return AssetPart{.mesh = *meshId, .material = *material};
    }

    [[nodiscard]] Result<renderer::MaterialId> materialFor(const cgltf_material* source) {
        if (source == nullptr) {
            return renderer_->addMaterial(renderer::MaterialDesc{});
        }
        if (const auto it = materials_.find(source); it != materials_.end()) {
            return it->second;
        }
        renderer::MaterialDesc desc;
        const float strength =
            source->has_emissive_strength != 0 ? source->emissive_strength.emissive_strength : 1.0F;
        for (std::size_t i = 0; i < 3; ++i) {
            desc.emissive.at(i) = source->emissive_factor[i] * strength;
        }
        if (source->has_pbr_metallic_roughness != 0) {
            const cgltf_pbr_metallic_roughness& pbr = source->pbr_metallic_roughness;
            std::ranges::copy(pbr.base_color_factor, desc.baseColorFactor.begin());
            desc.metallic = pbr.metallic_factor;
            desc.roughness = pbr.roughness_factor;
            if (auto id = image(pbr.base_color_texture, renderer::ImageEncoding::Srgb); id) {
                desc.baseColor = *id;
            } else {
                return std::unexpected(id.error());
            }
            if (auto id = image(pbr.metallic_roughness_texture, renderer::ImageEncoding::Linear);
                id) {
                desc.metalRough = *id;
            } else {
                return std::unexpected(id.error());
            }
        }
        if (source->has_specular != 0) {
            desc.specular = source->specular.specular_factor;
        }
        desc.normalScale = source->normal_texture.scale;
        if (auto id = image(source->normal_texture, renderer::ImageEncoding::Linear); id) {
            desc.normal = *id;
        } else {
            return std::unexpected(id.error());
        }
        if (auto id = image(source->emissive_texture, renderer::ImageEncoding::Srgb); id) {
            desc.emissiveImage = *id;
        } else {
            return std::unexpected(id.error());
        }
        auto material = renderer_->addMaterial(desc);
        if (material) {
            materials_.emplace(source, *material);
        }
        return material;
    }

    /// Decodes a texture's image once per encoding; absent textures map to the null id.
    [[nodiscard]] Result<renderer::ImageId> image(const cgltf_texture_view& view,
                                                  renderer::ImageEncoding encoding) {
        if (view.texture == nullptr || view.texture->image == nullptr) {
            return renderer::ImageId{};
        }
        const cgltf_image* source = view.texture->image;
        const auto key = std::pair{source, encoding};
        if (const auto it = images_.find(key); it != images_.end()) {
            return it->second;
        }
        if (source->buffer_view == nullptr) {
            return makeError(ErrorCode::Unsupported, "glTF image is not embedded: " + name_);
        }
        const auto* bytes =
            static_cast<const stbi_uc*>(cgltf_buffer_view_data(source->buffer_view));
        if (bytes == nullptr || source->buffer_view->size == 0 ||
            source->buffer_view->size > static_cast<cgltf_size>(std::numeric_limits<int>::max())) {
            return makeError(ErrorCode::InvalidArgument,
                             "glTF image buffer view is empty or oversized: " + name_);
        }
        int width = 0;
        int height = 0;
        int channels = 0;
        const std::unique_ptr<stbi_uc, StbiDeleter> pixels(stbi_load_from_memory(
            bytes, static_cast<int>(source->buffer_view->size), &width, &height, &channels, 4));
        if (pixels == nullptr) {
            return makeError(ErrorCode::InvalidArgument, "glTF image decode failed (" +
                                                             std::string(stbi_failure_reason()) +
                                                             "): " + name_);
        }
        const auto texels = std::as_bytes(std::span(
            pixels.get(), static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4));
        auto id =
            renderer_->addImage(renderer::ImageData{.width = static_cast<std::uint32_t>(width),
                                                    .height = static_cast<std::uint32_t>(height),
                                                    .rgba8 = texels,
                                                    .encoding = encoding,
                                                    .name = name_});
        if (id) {
            images_.emplace(key, *id);
        }
        return id;
    }

    renderer::Renderer* renderer_;
    const cgltf_data* data_;
    std::string name_;
    std::map<const cgltf_material*, renderer::MaterialId> materials_;
    std::map<std::pair<const cgltf_image*, renderer::ImageEncoding>, renderer::ImageId> images_;
};

[[nodiscard]] Result<CgltfData> parse(std::span<const std::byte> file, std::string_view name) {
    const cgltf_options options{};
    cgltf_data* raw = nullptr;
    if (cgltf_parse(&options, file.data(), file.size(), &raw) != cgltf_result_success) {
        return makeError(ErrorCode::InvalidArgument, "glTF parse failed: " + std::string(name));
    }
    CgltfData data(raw);
    for (const cgltf_buffer& buffer : std::span(data->buffers, data->buffers_count)) {
        if (buffer.uri != nullptr && std::strncmp(buffer.uri, "data:", 5) != 0) {
            return makeError(ErrorCode::Unsupported,
                             "glTF with external buffers is unsupported: " + std::string(name));
        }
    }
    if (cgltf_load_buffers(&options, data.get(), nullptr) != cgltf_result_success ||
        cgltf_validate(data.get()) != cgltf_result_success) {
        return makeError(ErrorCode::InvalidArgument, "glTF buffers invalid: " + std::string(name));
    }
    return data;
}

} // namespace

Result<std::uint32_t> AssetLibrary::loadGltf(renderer::Renderer& renderer,
                                             std::span<const std::byte> file,
                                             std::string_view name) {
    auto data = parse(file, name);
    if (!data) {
        return std::unexpected(data.error());
    }
    auto asset = Loader(renderer, **data, name).load();
    if (!asset) {
        return std::unexpected(asset.error());
    }
    assets_.push_back(std::move(*asset));
    return static_cast<std::uint32_t>(assets_.size() - 1);
}

Result<std::uint32_t> AssetLibrary::loadGltf(renderer::Renderer& renderer, std::string_view path) {
    auto file = platform::readFile(path);
    if (!file) {
        return std::unexpected(file.error());
    }
    const std::size_t slash = path.find_last_of("/\\");
    std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    name = name.substr(0, name.find_last_of('.'));
    return loadGltf(renderer, *file, name);
}

} // namespace kagami::runtime

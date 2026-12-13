// SPDX-License-Identifier: Apache-2.0
// Per-source cooking: meta sidecars, glTF models, procedural meshes, textures and scenes.

#include "cook_ies.hpp"
#include "cook_mesh.hpp"
#include "cooker.hpp"
#include "ingest_gltf.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/core/json.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/ktx2.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace kagami::cooker {
namespace {

using runtime::cooked::AssetType;

[[nodiscard]] std::string_view asText(std::span<const std::byte> bytes) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): UTF-8 bytes viewed as chars.
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

[[nodiscard]] Result<json::Doc> parseJson(std::span<const std::byte> bytes,
                                          const std::string& what) {
    auto doc = json::read(asText(bytes));
    if (!doc) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: {}", what, doc.error().message));
    }
    return doc;
}

/// Optional members of one hand-written JSON object. Absent members keep their defaults; the
/// first unknown key or wrongly typed member is kept in `error`, so a typo fails the cook instead
/// of silently cooking with a default.
struct Members {
    const yyjson_val* object;
    std::string path;
    std::optional<std::string> error;

    Members(const yyjson_val* json, std::string where,
            std::initializer_list<std::string_view> allowed)
        : object(json), path(std::move(where)) {
        if (object != nullptr && !yyjson_is_obj(object)) {
            error = std::format("{}: expected an object", path);
        } else if (auto key = json::unknownKey(object, allowed)) {
            error = std::format("{}: unknown key '{}'", path, *key);
        }
    }

    [[nodiscard]] std::string_view text(const char* key) {
        const yyjson_val* value = yyjson_obj_get(object, key);
        if (value != nullptr && !yyjson_is_str(value)) {
            expected(key, "a string");
        }
        return yyjson_is_str(value) ? std::string_view(yyjson_get_str(value), yyjson_get_len(value))
                                    : std::string_view{};
    }

    [[nodiscard]] float number(const char* key, float fallback) {
        return numbers<1>(key, {fallback})[0];
    }

    /// N > 1 reads an array of N numbers; N == 1 a single number.
    template <std::size_t N>
    [[nodiscard]] std::array<float, N> numbers(const char* key, std::array<float, N> fallback) {
        const yyjson_val* value = yyjson_obj_get(object, key);
        if (value == nullptr) {
            return fallback;
        }
        if constexpr (N == 1) {
            if (!yyjson_is_num(value)) {
                expected(key, "a number");
                return fallback;
            }
            return {static_cast<float>(yyjson_get_num(value))};
        } else {
            std::array<float, N> out{};
            for (std::size_t i = 0; i < N; ++i) {
                const yyjson_val* element = yyjson_arr_get(value, i);
                if (!yyjson_is_arr(value) || yyjson_arr_size(value) != N ||
                    !yyjson_is_num(element)) {
                    expected(key, std::format("an array of {} numbers", N));
                    return fallback;
                }
                out.at(i) = static_cast<float>(yyjson_get_num(element));
            }
            return out;
        }
    }

    [[nodiscard]] Vec3 vec3(const char* key, const Vec3& fallback) {
        const auto v = numbers<3>(key, {fallback.x, fallback.y, fallback.z});
        return {v[0], v[1], v[2]};
    }

    /// The recorded error, or success.
    [[nodiscard]] Result<void> result() const {
        if (error) {
            return makeError(ErrorCode::InvalidArgument, *error);
        }
        return {};
    }

private:
    void expected(const char* key, std::string_view what) {
        if (!error) {
            error = std::format("{}.{}: expected {}", path, key, what);
        }
    }
};

enum class SourceKind : std::uint8_t { Gltf, ProcMesh, Texture, Scene, LightProfile };

[[nodiscard]] Result<SourceKind> kindOf(const std::filesystem::path& path) {
    const std::string name = path.filename().string();
    if (name.ends_with(".glb")) {
        return SourceKind::Gltf;
    }
    if (name.ends_with(".procmesh.json")) {
        return SourceKind::ProcMesh;
    }
    if (name.ends_with(".scene.json")) {
        return SourceKind::Scene;
    }
    if (name.ends_with(".png") || name.ends_with(".jpg") || name.ends_with(".hdr")) {
        return SourceKind::Texture;
    }
    if (name.ends_with(".ies")) {
        return SourceKind::LightProfile;
    }
    return makeError(ErrorCode::Unsupported, std::format("{}: unknown source type", name));
}

[[nodiscard]] const char* extensionOf(AssetType type) {
    switch (type) {
    case AssetType::Mesh:
        return "kmesh";
    case AssetType::Texture:
        return "ktx2";
    case AssetType::Model:
        return "kmodel";
    case AssetType::Scene:
        return "kscene";
    case AssetType::LightProfile:
        return "kies";
    }
    return "bin";
}

[[nodiscard]] Result<std::filesystem::path>
resolve(const CookOptions& options, const std::filesystem::path& metaDir, std::string_view name) {
    const std::filesystem::path relative(name);
    if (name.empty() || name.contains('\0') || relative.is_absolute() || relative.has_root_name() ||
        name.contains(':') || name.contains('\\') ||
        std::ranges::any_of(relative, [](const auto& part) { return part == ".."; })) {
        return makeError(ErrorCode::InvalidArgument, "source path must be relative and contained");
    }
    std::error_code error;
    std::filesystem::path local = metaDir / relative;
    if (std::filesystem::exists(local, error) && !error) {
        return local;
    }
    error.clear();
    for (const std::filesystem::path& dir : options.searchPaths) {
        if (std::filesystem::exists(dir / relative, error) && !error) {
            return dir / relative;
        }
        error.clear();
    }
    return makeError(
        ErrorCode::NotFound,
        std::format("source '{}' not found beside its meta or on the search path", name));
}

[[nodiscard]] Result<TextureRole> roleOf(std::string_view role) {
    if (role.empty() || role == "color") {
        return TextureRole::Color;
    }
    if (role == "data") {
        return TextureRole::Data;
    }
    if (role == "hdr") {
        return TextureRole::Hdr;
    }
    return makeError(ErrorCode::InvalidArgument, std::format("unknown texture role '{}'", role));
}

/// Collects the artifacts of one source.
struct Output {
    const CookOptions* options = nullptr;
    CookStats* stats = nullptr;
    CookRecord record;

    std::string_view name; ///< Of the source; sub-assets append "/<sub-path>".

    /// Stores `bytes` as `<out>/data/<hash>.<ext>` unless that file exists and records it.
    [[nodiscard]] Result<void> add(const Guid& guid, std::string_view subPath, AssetType type,
                                   std::span<const std::byte> bytes,
                                   std::vector<Guid> dependencies = {}) {
        const Hash128 hash = hash128(bytes);
        const std::string path = std::format("data/{}.{}", toHex(hash), extensionOf(type));
        runtime::cooked::ManifestEntry entry{
            .guid = guid, .type = type, .contentHash = {hash.high, hash.low}, .size = bytes.size()};
        std::ranges::copy(path, entry.path.begin());
        // Longer names are cut to fit; they serve humans and lookups by short stems.
        const std::string fullName =
            subPath.empty() ? std::string(name) : std::format("{}/{}", name, subPath);
        std::ranges::copy(std::string_view(fullName).substr(0, entry.name.size() - 1),
                          entry.name.begin());
        // Content-addressed: an existing file is reused only when it holds these bytes, so a
        // recook repairs a damaged artifact.
        const std::filesystem::path file = options->outDir / path;
        std::error_code error;
        const bool present = std::filesystem::exists(file, error);
        if (error) {
            return makeError(ErrorCode::Io,
                             std::format("cannot inspect {}: {}", file.string(), error.message()));
        }
        bool reusable = false;
        if (present) {
            const auto existing = platform::readFile(file);
            reusable = existing && std::ranges::equal(*existing, bytes);
        }
        if (!reusable) {
            if (auto written = platform::writeFileAtomic(file, bytes); !written) {
                return std::unexpected(written.error());
            }
            ++stats->written;
        }
        record.entries.push_back(entry);
        record.dependencies.push_back(std::move(dependencies));
        return {};
    }
};

[[nodiscard]] Result<void> cookModel(Output& out, const Guid& guid,
                                     std::vector<runtime::cooked::Material> materials,
                                     std::vector<IngestedPart> parts) {
    constexpr float kInf = std::numeric_limits<float>::infinity();
    runtime::CookedModel model{.boundsMin = Vec3{kInf, kInf, kInf},
                               .boundsMax = Vec3{-kInf, -kInf, -kInf},
                               .materials = std::move(materials),
                               .parts = {}};
    std::vector<Guid> dependencies;
    for (IngestedPart& part : parts) {
        const runtime::CookedMesh mesh =
            cookMesh(std::move(part.vertices), std::move(part.indices));
        model.boundsMin = {std::min(model.boundsMin.x, mesh.boundsMin.x),
                           std::min(model.boundsMin.y, mesh.boundsMin.y),
                           std::min(model.boundsMin.z, mesh.boundsMin.z)};
        model.boundsMax = {std::max(model.boundsMax.x, mesh.boundsMax.x),
                           std::max(model.boundsMax.y, mesh.boundsMax.y),
                           std::max(model.boundsMax.z, mesh.boundsMax.z)};
        if (auto added =
                out.add(part.guid, part.name, AssetType::Mesh, runtime::writeCookedMesh(mesh));
            !added) {
            return added;
        }
        model.parts.push_back({.mesh = part.guid, .material = part.material});
        dependencies.push_back(part.guid);
    }
    // Every texture slot: an embedded image's GUID depends on its model, index and role, not on
    // its bytes, so only the dependency hash notices an edit. Update with cooked::Material.
    static_assert(sizeof(runtime::cooked::Material) == 432);
    for (const runtime::cooked::Material& material : model.materials) {
        for (const Guid& texture :
             {material.baseColor, material.normal, material.metalRough, material.emissiveTexture,
              material.transmissionTexture, material.thicknessTexture, material.clearcoatTexture,
              material.clearcoatRoughnessTexture, material.clearcoatNormalTexture,
              material.sheenColorTexture, material.sheenRoughnessTexture,
              material.anisotropyTexture, material.iridescenceTexture,
              material.iridescenceThicknessTexture, material.diffuseTransmissionTexture,
              material.diffuseTransmissionColorTexture}) {
            if (!texture.isNull() && !std::ranges::contains(dependencies, texture)) {
                dependencies.push_back(texture);
            }
        }
    }
    return out.add(guid, {}, AssetType::Model, runtime::writeCookedModel(model),
                   std::move(dependencies));
}

[[nodiscard]] Result<void> cookGltf(Output& out, const Source& source) {
    auto ingested = ingestGltf(source.bytes, source.guid);
    if (!ingested) {
        return std::unexpected(ingested.error());
    }
    for (const IngestedImage& image : ingested->images) {
        auto texture = cookTexture(image.encoded, image.role, out.options->jobs);
        if (!texture) {
            return std::unexpected(texture.error());
        }
        if (auto added =
                out.add(image.guid, image.name, AssetType::Texture, runtime::writeKtx2(*texture));
            !added) {
            return added;
        }
    }
    return cookModel(out, source.guid, std::move(ingested->materials), std::move(ingested->parts));
}

/// `members` read every parameter of `mesh`; fails with the first parameter error.
[[nodiscard]] Result<runtime::MeshBuffers> checked(const Members& members,
                                                   runtime::MeshBuffers mesh) {
    if (auto valid = members.result(); !valid) {
        return std::unexpected(valid.error());
    }
    return mesh;
}

[[nodiscard]] Result<runtime::MeshBuffers> procMesh(const yyjson_val* recipe) {
    if (!yyjson_is_obj(recipe)) {
        return makeError(ErrorCode::InvalidArgument, "recipe: expected an object");
    }
    const yyjson_val* shapeValue = yyjson_obj_get(recipe, "shape");
    const std::string_view shape =
        yyjson_is_str(shapeValue)
            ? std::string_view(yyjson_get_str(shapeValue), yyjson_get_len(shapeValue))
            : std::string_view{};
    if (shape == "room") {
        Members m(recipe, std::string(shape),
                  {"shape", "material", "interior", "wallThickness", "windowSize", "windowSill"});
        const runtime::RoomDesc defaults{};
        const auto window =
            m.numbers<2>("windowSize", {defaults.windowSize.x, defaults.windowSize.y});
        const runtime::RoomDesc desc{.interior = m.vec3("interior", defaults.interior),
                                     .wallThickness =
                                         m.number("wallThickness", defaults.wallThickness),
                                     .windowSize = {window[0], window[1]},
                                     .windowSill = m.number("windowSill", defaults.windowSill)};
        return checked(m, runtime::makeRoom(desc));
    }
    if (shape == "box") {
        Members m(recipe, std::string(shape), {"shape", "material", "min", "max"});
        runtime::MeshBuffers mesh;
        runtime::appendBox(mesh, m.vec3("min", {-0.5F, -0.5F, -0.5F}),
                           m.vec3("max", {0.5F, 0.5F, 0.5F}));
        return checked(m, std::move(mesh));
    }
    if (shape == "sphere") {
        Members m(recipe, std::string(shape), {"shape", "material", "radius", "rings", "segments"});
        const float radius = m.number("radius", 0.5F);
        const float rings = m.number("rings", 16.0F);
        const float segments = m.number("segments", 32.0F);
        if (auto valid = m.result(); !valid) {
            return std::unexpected(valid.error());
        }
        if (!std::isfinite(radius) || radius <= 0.0F || !std::isfinite(rings) || rings < 2.0F ||
            rings > 1024.0F || std::trunc(rings) != rings || !std::isfinite(segments) ||
            segments < 3.0F || segments > 1024.0F || std::trunc(segments) != segments) {
            return makeError(
                ErrorCode::InvalidArgument,
                "sphere requires positive radius, integer rings 2..1024, and segments 3..1024");
        }
        return runtime::makeSphere(radius, static_cast<std::uint32_t>(rings),
                                   static_cast<std::uint32_t>(segments));
    }
    if (shape == "plane") {
        Members m(recipe, std::string(shape), {"shape", "material", "size"});
        const float size = m.number("size", 1.0F);
        return checked(m, runtime::makePlane(size));
    }
    if (shape == "panel") {
        const Members m(recipe, std::string(shape), {"shape", "material"});
        return checked(m, runtime::makePanel());
    }
    return makeError(ErrorCode::InvalidArgument,
                     std::format("unknown procedural shape '{}'", shape));
}

[[nodiscard]] Result<void> cookProcMesh(Output& out, const Source& source) {
    auto doc = parseJson(source.bytes, source.path.string());
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const yyjson_val* root = yyjson_doc_get_root(doc->get());
    auto mesh = procMesh(root);
    if (!mesh) {
        return std::unexpected(mesh.error());
    }
    Members m(yyjson_obj_get(root, "material"), "material",
              {"baseColor", "emissive", "metallic", "roughness"});
    const runtime::cooked::Material defaults{};
    const Vec4& d = defaults.baseColorFactor;
    const auto color = m.numbers<4>("baseColor", {d.x, d.y, d.z, d.w});
    std::vector<runtime::cooked::Material> materials{{
        .baseColorFactor = {color[0], color[1], color[2], color[3]},
        .emissive = m.vec3("emissive", defaults.emissive),
        .metallic = m.number("metallic", defaults.metallic),
        .roughness = m.number("roughness", defaults.roughness),
    }};
    if (auto valid = m.result(); !valid) {
        return valid;
    }
    std::vector<IngestedPart> parts;
    parts.push_back({.vertices = std::move(mesh->vertices),
                     .indices = std::move(mesh->indices),
                     .material = 0,
                     .guid = deriveGuid(source.guid, "part/0"),
                     .name = "part/0"});
    return cookModel(out, source.guid, std::move(materials), std::move(parts));
}

[[nodiscard]] Result<void> cookScene(Output& out, const Source& source) {
    auto registry = runtime::parseSceneJson(asText(source.bytes));
    if (!registry) {
        return std::unexpected(registry.error());
    }
    std::vector<Guid> dependencies;
    registry->each<runtime::Model>([&dependencies](runtime::Entity, const runtime::Model& model) {
        dependencies.push_back(model.asset);
    });
    registry->each<runtime::Light>([&dependencies](runtime::Entity, const runtime::Light& light) {
        for (const Guid& guid : {light.ies, light.gobo}) {
            if (!guid.isNull()) {
                dependencies.push_back(guid);
            }
        }
    });
    registry->each<runtime::ParticleEmitter>(
        [&dependencies](runtime::Entity, const runtime::ParticleEmitter& emitter) {
            if (!emitter.texture.isNull()) {
                dependencies.push_back(emitter.texture);
            }
        });
    std::ranges::sort(dependencies);
    dependencies.erase(std::ranges::unique(dependencies).begin(), dependencies.end());
    return out.add(source.guid, {}, AssetType::Scene, runtime::writeCookedScene(*registry),
                   std::move(dependencies));
}

} // namespace

Result<Source> loadSource(const CookOptions& options, const std::filesystem::path& metaPath) {
    auto meta = platform::readFile(metaPath);
    if (!meta) {
        return std::unexpected(meta.error());
    }
    auto doc = parseJson(*meta, metaPath.string());
    if (!doc) {
        return std::unexpected(doc.error());
    }
    Members m(yyjson_doc_get_root(doc->get()), metaPath.string(), {"guid", "role", "source"});
    const std::optional<Guid> guid = parseGuid(m.text("guid"));
    const std::string_view roleName = m.text("role");
    const std::string_view named = m.text("source");
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    if (!guid || guid->isNull()) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format(R"({}: missing or invalid "guid" (for example "{}"))",
                                     metaPath.string(), toString(randomGuid())));
    }
    auto role = roleOf(roleName);
    if (!role) {
        return std::unexpected(role.error());
    }
    // `<name>.meta.json` describes `<name>` unless it names a `source` on the search path.
    std::string name = metaPath.filename().string();
    name.resize(name.size() - std::string_view(".meta.json").size());
    if (!named.empty()) {
        name = named;
    }
    auto path = resolve(options, metaPath.parent_path(), name);
    if (!path) {
        return std::unexpected(path.error());
    }
    auto bytes = platform::readFile(*path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    BinaryWriter keyed;
    keyed.u32(kCookerVersion);
    keyed.u32(runtime::cooked::kSchemaVersion);
    keyed.u32(runtime::kSchemaVersion);
    keyed.u64(meta->size());
    keyed.bytes(*meta);
    keyed.u64(bytes->size());
    keyed.bytes(*bytes);
    std::string stem = metaPath.filename().string();
    stem.resize(std::min(stem.find('.'), stem.size()));
    return Source{.guid = *guid,
                  .name = std::move(stem),
                  .path = std::move(*path),
                  .role = *role,
                  .bytes = std::move(*bytes),
                  .key = hash128(keyed.view())};
}

Result<CookRecord> cookSource(const CookOptions& options, const Source& source, CookStats& stats) {
    auto kind = kindOf(source.path);
    if (!kind) {
        return std::unexpected(kind.error());
    }
    Output out{
        .options = &options, .stats = &stats, .record = {.key = source.key}, .name = source.name};
    Result<void> cooked;
    switch (*kind) {
    case SourceKind::Gltf:
        cooked = cookGltf(out, source);
        break;
    case SourceKind::ProcMesh:
        cooked = cookProcMesh(out, source);
        break;
    case SourceKind::Scene:
        cooked = cookScene(out, source);
        break;
    case SourceKind::Texture: {
        auto texture = cookTexture(source.bytes, source.role, options.jobs);
        cooked = texture
                     ? out.add(source.guid, {}, AssetType::Texture, runtime::writeKtx2(*texture))
                     : std::unexpected(texture.error());
        break;
    }
    case SourceKind::LightProfile: {
        auto profile = cookIes(source.bytes);
        cooked = profile ? out.add(source.guid, {}, AssetType::LightProfile,
                                   runtime::writeCookedLightProfile(*profile))
                         : std::unexpected(profile.error());
        break;
    }
    }
    if (!cooked) {
        return std::unexpected(
            Error{.code = cooked.error().code,
                  .message = std::format("{}: {}", source.path.string(), cooked.error().message)});
    }
    return std::move(out.record);
}

} // namespace kagami::cooker

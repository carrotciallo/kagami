// SPDX-License-Identifier: Apache-2.0
// JSON source scene reader and cooked scenes (docs/data_model.md §3). Field access is a generic
// walk over the generated reflection tables; values move through memcpy, so no typed casts are
// needed. The JSON writer is scene_json_writer.cpp.

#include "scene_prefabs.hpp"
#include "validation.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <map>
#include <utility>

namespace kagami::runtime {
namespace {

using reflect::FieldInfo;
using reflect::FieldKind;
using reflect::TypeInfo;

constexpr std::uint32_t kCookedSceneMagic = 0x4E43534BU; // "KSCN"

using IdMap = std::map<std::uint64_t, Entity, std::less<>>; ///< Scene id -> entity.

std::unexpected<Error> invalid(const std::string& path, std::string_view what) {
    return makeError(ErrorCode::InvalidArgument, std::format("{}: {}", path, what));
}

template <typename T>
void store(std::span<std::byte> dst, const T& value) {
    std::memcpy(dst.data(), &value, sizeof(T));
}

/// Whether `value` (JSON numbers are finite doubles) narrows to T without overflow.
template <typename T>
[[nodiscard]] bool fitsIn(double value) {
    return std::abs(value) <= static_cast<double>(std::numeric_limits<T>::max());
}

/// Reads an array of `out.size()` numbers.
template <typename T>
Result<void> readNumbers(yyjson_val* value, std::span<T> out, const std::string& path) {
    if (!yyjson_is_arr(value) || yyjson_arr_size(value) != out.size()) {
        return invalid(path, std::format("expected an array of {} numbers", out.size()));
    }
    for (std::size_t i = 0; i < out.size(); ++i) {
        yyjson_val const* item = yyjson_arr_get(value, i);
        if (!yyjson_is_num(item)) {
            return invalid(path, "expected a number");
        }
        if (!fitsIn<T>(yyjson_get_num(item))) {
            return invalid(path, "number out of range");
        }
        out[i] = static_cast<T>(yyjson_get_num(item));
    }
    return {};
}

Result<void> readStruct(const TypeInfo& type, yyjson_val const* object, std::span<std::byte> dst,
                        const IdMap& ids, const std::string& path);

Result<void> readNumber(FieldKind kind, yyjson_val const* value, std::span<std::byte> dst,
                        const std::string& path) {
    if (kind == FieldKind::Float || kind == FieldKind::Double) {
        if (!yyjson_is_num(value)) {
            return invalid(path, "expected a number");
        }
        if (kind == FieldKind::Float) {
            if (!fitsIn<float>(yyjson_get_num(value))) {
                return invalid(path, "number out of float range");
            }
            store(dst, static_cast<float>(yyjson_get_num(value)));
        } else {
            store(dst, yyjson_get_num(value));
        }
        return {};
    }
    if (kind == FieldKind::Int32) {
        const bool fits =
            yyjson_is_uint(value)
                ? std::in_range<std::int32_t>(yyjson_get_uint(value))
                : yyjson_is_sint(value) && std::in_range<std::int32_t>(yyjson_get_sint(value));
        if (!fits) {
            return invalid(path, "expected a 32-bit integer");
        }
        store(dst, static_cast<std::int32_t>(yyjson_get_sint(value)));
        return {};
    }
    if (!yyjson_is_uint(value)) {
        return invalid(path, "expected an unsigned integer");
    }
    if (kind == FieldKind::UInt64) {
        store(dst, yyjson_get_uint(value));
        return {};
    }
    if (yyjson_get_uint(value) > std::numeric_limits<std::uint32_t>::max()) {
        return invalid(path, "expected an unsigned 32-bit integer");
    }
    store(dst, static_cast<std::uint32_t>(yyjson_get_uint(value)));
    return {};
}

template <typename T, std::size_t N>
Result<void> readVector(yyjson_val* value, std::span<std::byte> dst, const std::string& path) {
    std::array<T, N> values{};
    if (auto read = readNumbers<T>(value, values, path); !read) {
        return read;
    }
    std::memcpy(dst.data(), values.data(), sizeof(values));
    return {};
}

Result<void> readEntity(yyjson_val const* value, std::span<std::byte> dst, const IdMap& ids,
                        const std::string& path) {
    if (!yyjson_is_uint(value)) {
        return invalid(path, "expected a scene entity id");
    }
    const std::uint64_t id = yyjson_get_uint(value);
    if (id == 0) {
        store(dst, Entity{});
        return {};
    }
    const auto it = ids.find(id);
    if (it == ids.end()) {
        return invalid(path, std::format("no entity with id {}", id));
    }
    store(dst, it->second);
    return {};
}

Result<void> readText(const FieldInfo& field, yyjson_val const* value, std::span<std::byte> dst,
                      const std::string& path) {
    const std::string_view text =
        yyjson_is_str(value) ? std::string_view(yyjson_get_str(value), yyjson_get_len(value))
                             : std::string_view();
    if (field.kind == FieldKind::Guid) {
        const std::optional<Guid> guid = yyjson_is_str(value) ? parseGuid(text) : std::nullopt;
        if (!guid) {
            return invalid(path, "expected a GUID string");
        }
        store(dst, *guid);
        return {};
    }
    if (field.kind == FieldKind::String64) {
        if (!yyjson_is_str(value) || text.size() >= dst.size()) {
            return invalid(path,
                           std::format("expected a string of at most {} bytes", dst.size() - 1));
        }
        // String64 is NUL-padded and read back with strnlen, so an embedded NUL would truncate the
        // value instead of being rejected. Check it where the text enters the fixed-size buffer.
        if (text.contains('\0')) {
            return invalid(path, "expected a string without NUL");
        }
        std::ranges::fill(dst, std::byte{0});
        std::memcpy(dst.data(), text.data(), text.size());
        return {};
    }
    const auto& values = field.enumInfo->values;
    const auto it = std::ranges::find(values, text, &reflect::EnumValue::name);
    if (!yyjson_is_str(value) || it == values.end()) {
        return invalid(path, std::format("expected a {} name", field.enumInfo->name));
    }
    store(dst, it->value);
    return {};
}

// NOLINTNEXTLINE(misc-no-recursion): nested schema structs; depth is bounded by the schema.
Result<void> readElement(const FieldInfo& field, yyjson_val* value, std::span<std::byte> dst,
                         const IdMap& ids, const std::string& path) {
    switch (field.kind) {
    case FieldKind::Float:
    case FieldKind::Double:
    case FieldKind::Int32:
    case FieldKind::UInt32:
    case FieldKind::UInt64:
        return readNumber(field.kind, value, dst, path);
    case FieldKind::Float2:
        return readVector<float, 2>(value, dst, path);
    case FieldKind::Float3:
        return readVector<float, 3>(value, dst, path);
    case FieldKind::Float4:
    case FieldKind::Quat:
        return readVector<float, 4>(value, dst, path);
    case FieldKind::Double3:
        return readVector<double, 3>(value, dst, path);
    case FieldKind::Guid:
    case FieldKind::String64:
    case FieldKind::Enum:
        return readText(field, value, dst, path);
    case FieldKind::Entity:
        return readEntity(value, dst, ids, path);
    case FieldKind::Struct:
        return readStruct(*field.type, value, dst, ids, path);
    case FieldKind::UInt2:
    case FieldKind::UInt3:
    case FieldKind::UInt4:
    case FieldKind::Float3x3:
    case FieldKind::Float3x4:
    case FieldKind::Float4x4:
    case FieldKind::Address:
    case FieldKind::Padding:
        break;
    }
    return invalid(path, "field kind is not valid in scenes");
}

// NOLINTNEXTLINE(misc-no-recursion): nested schema structs; depth is bounded by the schema.
Result<void> readStruct(const TypeInfo& type, yyjson_val const* object, std::span<std::byte> dst,
                        const IdMap& ids, const std::string& path) {
    if (!yyjson_is_obj(object)) {
        return invalid(path, std::format("expected a {} object", type.name));
    }
    yyjson_val* key = nullptr;
    yyjson_obj_iter iter = yyjson_obj_iter_with(object);
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const std::string_view name(yyjson_get_str(key), yyjson_get_len(key));
        const std::string fieldPath = path + "." + std::string(name);
        const auto field = std::ranges::find(type.fields, name, &FieldInfo::name);
        if (field == type.fields.end() || field->kind == FieldKind::Padding) {
            return invalid(fieldPath, std::format("{} has no such field", type.name));
        }
        yyjson_val* value = yyjson_obj_iter_get_val(key);
        const std::span<std::byte> bytes = dst.subspan(field->offset, field->size);
        if (field->count == 0) {
            if (auto read = readElement(*field, value, bytes, ids, fieldPath); !read) {
                return read;
            }
            continue;
        }
        if (!yyjson_is_arr(value) || yyjson_arr_size(value) != field->count) {
            return invalid(fieldPath, std::format("expected an array of {}", field->count));
        }
        const std::uint32_t size = reflect::elementSize(*field);
        for (std::uint32_t i = 0; i < field->count; ++i) {
            if (auto read = readElement(*field, yyjson_arr_get(value, i),
                                        bytes.subspan(std::size_t{i} * size, size), ids,
                                        std::format("{}[{}]", fieldPath, i));
                !read) {
                return read;
            }
        }
    }
    return {};
}

std::span<std::byte> bytesOf(void* storage, const TypeInfo& type) {
    return {static_cast<std::byte*>(storage), type.size};
}

template <std::size_t N>
std::optional<std::uint32_t> findType(const std::array<reflect::TypeOps, N>& types,
                                      std::string_view name) {
    for (std::uint32_t id = 0; id < N; ++id) {
        if (types[id].info->name == name) {
            return id;
        }
    }
    return std::nullopt;
}

Result<void> readResources(yyjson_val const* resources, Registry& registry) {
    if (resources == nullptr) {
        return {};
    }
    if (!yyjson_is_obj(resources)) {
        return invalid("resources", "expected an object");
    }
    yyjson_val* key = nullptr;
    yyjson_obj_iter iter = yyjson_obj_iter_with(resources);
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const std::string path =
            "resources." + std::string(yyjson_get_str(key), yyjson_get_len(key));
        const std::optional<std::uint32_t> id =
            findType(kResources, {yyjson_get_str(key), yyjson_get_len(key)});
        if (!id) {
            return invalid(path, "unknown resource");
        }
        const TypeInfo& info = *kResources[*id].info;
        if (auto read = readStruct(info, yyjson_obj_iter_get_val(key),
                                   bytesOf(registry.resource(*id), info), {}, path);
            !read) {
            return read;
        }
    }
    return {};
}

/// The entity's component mask; validates the entity's shape but not component values.
Result<ComponentMask> entityMask(yyjson_val const* item, const std::string& path) {
    yyjson_val const* id = yyjson_obj_get(item, "id");
    if (!yyjson_is_uint(id) || yyjson_get_uint(id) == 0) {
        return invalid(path + ".id", "expected a positive integer");
    }
    yyjson_val const* components = yyjson_obj_get(item, "components");
    if (yyjson_obj_size(item) != (components != nullptr ? 2U : 1U)) {
        return invalid(path, "only 'id' and 'components' are allowed");
    }
    if (components == nullptr) {
        return ComponentMask{0};
    }
    if (!yyjson_is_obj(components)) {
        return invalid(path + ".components", "expected an object");
    }
    ComponentMask mask = 0;
    yyjson_val const* key = nullptr;
    yyjson_obj_iter iter = yyjson_obj_iter_with(components);
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const std::optional<std::uint32_t> component =
            findType(kComponents, {yyjson_get_str(key), yyjson_get_len(key)});
        if (!component) {
            return invalid(path + ".components." +
                               std::string(yyjson_get_str(key), yyjson_get_len(key)),
                           "unknown component");
        }
        mask |= ComponentMask{1} << *component;
    }
    return mask;
}

Result<void> readComponents(yyjson_val const* item, Entity entity, Registry& registry,
                            const IdMap& ids, const std::string& path) {
    yyjson_val const* components = yyjson_obj_get(item, "components");
    if (components == nullptr) {
        return {};
    }
    yyjson_val* key = nullptr;
    yyjson_obj_iter iter = yyjson_obj_iter_with(components);
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const std::optional<std::uint32_t> id =
            findType(kComponents, {yyjson_get_str(key), yyjson_get_len(key)});
        KAGAMI_ASSERT(id.has_value(), "entityMask() rejects unknown component names");
        const TypeInfo& info = *kComponents[*id].info;
        if (auto read = readStruct(info, yyjson_obj_iter_get_val(key),
                                   bytesOf(registry.component(entity, *id), info), ids,
                                   path + ".components." + yyjson_get_str(key));
            !read) {
            return read;
        }
    }
    return {};
}

// NOLINTNEXTLINE(misc-no-recursion): bounded by kMaxPrefabDepth (8) and cycle detection.
Result<Registry> parseCurrent(yyjson_val const* root, const PrefabResolver& resolver,
                              std::vector<Guid>& stack, SceneIds* directIds,
                              std::vector<ExpandedPrefab>* expanded) {
    Registry registry;
    if (auto read = readResources(yyjson_obj_get(root, "resources"), registry); !read) {
        return std::unexpected(read.error());
    }
    if (auto fog = validateFog(registry.resource<Fog>()); !fog) {
        return invalid("resources.Fog", fog.error().message);
    }
    if (auto environment = validateEnvironment(registry.resource<Environment>()); !environment) {
        return invalid("resources.Environment", environment.error().message);
    }
    if (auto camera = validateCamera(registry.resource<Camera>()); !camera) {
        return invalid("resources.Camera", camera.error().message);
    }
    auto metadata = parseSceneMetadataFromRoot(root);
    if (!metadata) {
        return std::unexpected(metadata.error());
    }
    yyjson_val const* entities = yyjson_obj_get(root, "entities");
    if (!yyjson_is_arr(entities)) {
        return invalid("entities", "expected an array");
    }
    // Pass 1 creates every entity, so entity fields may refer forward.
    IdMap ids;
    std::vector<Entity> created;
    for (std::size_t i = 0; i < yyjson_arr_size(entities); ++i) {
        const std::string path = std::format("entities[{}]", i);
        yyjson_val const* item = yyjson_arr_get(entities, i);
        const Result<ComponentMask> mask = entityMask(item, path);
        if (!mask) {
            return std::unexpected(mask.error());
        }
        const Entity entity = registry.create(*mask);
        const std::uint64_t sceneId = yyjson_get_uint(yyjson_obj_get(item, "id"));
        if (!ids.emplace(sceneId, entity).second) {
            return invalid(path + ".id", "duplicate entity id");
        }
        if (directIds != nullptr) {
            directIds->add(sceneId, entity);
        }
        created.push_back(entity);
    }
    for (std::size_t i = 0; i < created.size(); ++i) {
        if (auto read = readComponents(yyjson_arr_get(entities, i), created[i], registry, ids,
                                       std::format("entities[{}]", i));
            !read) {
            return std::unexpected(read.error());
        }
        if (auto valid = validateEntity(registry, created[i]); !valid) {
            return invalid(std::format("entities[{}].components", i), valid.error().message);
        }
    }
    if (!metadata->prefabs.empty() && resolver) {
        if (auto added = expandPrefabs(registry, metadata->prefabs, resolver, stack, expanded);
            !added) {
            return std::unexpected(added.error());
        }
    }
    // The cross-entity rules (one Sun); per-entity errors above carry the entity's path.
    if (auto loaded = validateLoaded(registry); !loaded) {
        return invalid("entities", loaded.error().message);
    }
    return registry;
}

} // namespace

// NOLINTNEXTLINE(misc-no-recursion): bounded by kMaxPrefabDepth (8) and cycle detection.
Result<Registry> parseSceneWithStack(std::string_view json, const PrefabResolver& resolver,
                                     std::vector<Guid>& stack, SceneIds* directIds,
                                     std::vector<ExpandedPrefab>* expanded) {
    auto doc = json::read(json);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    yyjson_val const* root = yyjson_doc_get_root(doc->get());
    yyjson_val const* version = yyjson_obj_get(root, "schema_version");
    if (!yyjson_is_obj(root) || !yyjson_is_uint(version)) {
        return invalid("scene", "expected an object with an unsigned schema_version");
    }
    if (yyjson_get_uint(version) != kSchemaVersion) {
        auto migrated = migrateSceneJson(json);
        if (!migrated) {
            return std::unexpected(migrated.error());
        }
        doc = json::read(*migrated);
        KAGAMI_ASSERT(doc.has_value(), "a migrated scene is valid JSON");
        root = yyjson_doc_get_root(doc->get());
    }
    yyjson_val const* key = nullptr;
    yyjson_obj_iter iter = yyjson_obj_iter_with(root);
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const std::string_view name(yyjson_get_str(key), yyjson_get_len(key));
        if (name != "schema_version" && name != "resources" && name != "entities" &&
            name != "groups" && name != "prefabs") {
            return invalid(std::string(name), "unknown top-level key");
        }
    }
    return parseCurrent(root, resolver, stack, directIds, expanded);
}

Result<Registry> parseSceneJson(std::string_view json) {
    return parseSceneJson(json, {});
}

Result<Registry> parseSceneJson(std::string_view json, const PrefabResolver& resolver,
                                std::vector<ExpandedPrefab>* expanded) {
    std::vector<Guid> stack;
    return parseSceneWithStack(json, resolver, stack, nullptr, expanded);
}

Result<void> readStructJson(const reflect::TypeInfo& type, std::string_view json,
                            std::span<std::byte> bytes, const SceneIds& ids) {
    KAGAMI_ASSERT(bytes.size() == type.size, "struct storage size mismatch");
    const auto doc = json::read(json);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    return readStruct(type, yyjson_doc_get_root(doc->get()), bytes, ids.entities,
                      std::string(type.name));
}

Result<std::vector<Camera>> readCameraPath(std::string_view json, std::string_view name) {
    const auto doc = json::read(json);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const std::string path(name);
    yyjson_val const* cameras =
        yyjson_obj_getn(yyjson_doc_get_root(doc->get()), name.data(), name.size());
    if (!yyjson_is_arr(cameras) || yyjson_arr_size(cameras) == 0) {
        return invalid(path, "no such camera path");
    }
    std::vector<Camera> result;
    const auto read = [&](yyjson_val const* value) -> Result<void> {
        Camera camera;
        auto r = readStruct(reflection::kCameraInfo, value,
                            std::as_writable_bytes(std::span(&camera, 1)), IdMap{},
                            std::format("{}[{}]", path, result.size()));
        if (r) {
            result.push_back(camera);
        }
        return r;
    };
    for (std::size_t i = 0; i < yyjson_arr_size(cameras); ++i) {
        yyjson_val const* entry = yyjson_arr_get(cameras, i);
        const bool group = yyjson_is_arr(entry);
        for (std::size_t j = 0; j < (group ? yyjson_arr_size(entry) : 1); ++j) {
            if (auto r = read(group ? yyjson_arr_get(entry, j) : entry); !r) {
                return std::unexpected(r.error());
            }
        }
    }
    return result;
}

std::vector<std::byte> writeCookedScene(const Registry& registry) {
    BinaryWriter out;
    out.u32(kCookedSceneMagic);
    out.u32(kSchemaVersion);
    registry.writeCanonical(out);
    return out.take();
}

Result<Registry> readCookedScene(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    if (in.u32() != kCookedSceneMagic || in.u32() != kSchemaVersion || !in.ok()) {
        return makeError(ErrorCode::InvalidArgument,
                         "not a cooked scene of this schema version (re-cook the source)");
    }
    auto registry = Registry::readCanonical(in);
    if (registry && in.remaining() != 0) {
        return makeError(ErrorCode::InvalidArgument, "trailing bytes after the cooked scene");
    }
    return registry;
}

} // namespace kagami::runtime

// SPDX-License-Identifier: Apache-2.0
// JSON source scenes and cooked scenes (docs/data_model.md §3). Field access is a generic walk
// over the generated reflection tables; values move through memcpy, so no typed casts are needed.

#include "json_doc.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <limits>
#include <map>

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

template <typename T>
T load(std::span<const std::byte> src) {
    T value{};
    std::memcpy(&value, src.data(), sizeof(T));
    return value;
}

std::uint32_t elementSize(const FieldInfo& field) {
    return field.count == 0 ? field.size : field.size / field.count;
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
        out[i] = static_cast<T>(yyjson_get_num(item));
    }
    return {};
}

Result<void> readStruct(const TypeInfo& type, yyjson_val const* object, std::span<std::byte> dst,
                        const IdMap& ids, const std::string& path);

yyjson_mut_val* key(yyjson_mut_doc* doc, std::string_view name) {
    return yyjson_mut_strn(doc, name.data(), name.size());
}

Result<void> readNumber(FieldKind kind, yyjson_val const* value, std::span<std::byte> dst,
                        const std::string& path) {
    using I32 = std::numeric_limits<std::int32_t>;
    if (kind == FieldKind::Float || kind == FieldKind::Double) {
        if (!yyjson_is_num(value)) {
            return invalid(path, "expected a number");
        }
        if (kind == FieldKind::Float) {
            store(dst, static_cast<float>(yyjson_get_num(value)));
        } else {
            store(dst, yyjson_get_num(value));
        }
        return {};
    }
    if (kind == FieldKind::Int32) {
        if (!yyjson_is_int(value) || yyjson_get_sint(value) < I32::min() ||
            yyjson_get_sint(value) > I32::max()) {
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
        const std::uint32_t size = elementSize(*field);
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

yyjson_mut_val* writeStruct(yyjson_mut_doc* doc, const TypeInfo& type,
                            std::span<const std::byte> src,
                            const std::map<std::uint64_t, std::uint64_t>& ids);

// NOLINTNEXTLINE(misc-no-recursion): nested schema structs; depth is bounded by the schema.
yyjson_mut_val* writeElement(yyjson_mut_doc* doc, const FieldInfo& field,
                             std::span<const std::byte> src,
                             const std::map<std::uint64_t, std::uint64_t>& ids) {
    const auto numbers = [&]<typename T>(std::size_t count) {
        yyjson_mut_val* array = yyjson_mut_arr(doc);
        for (std::size_t i = 0; i < count; ++i) {
            const T value = load<T>(src.subspan(i * sizeof(T)));
            yyjson_mut_arr_append(array, std::is_same_v<T, float>
                                             ? yyjson_mut_float(doc, static_cast<float>(value))
                                             : yyjson_mut_real(doc, value));
        }
        return array;
    };
    switch (field.kind) {
    case FieldKind::Float:
        return yyjson_mut_float(doc, load<float>(src));
    case FieldKind::Double:
        return yyjson_mut_real(doc, load<double>(src));
    case FieldKind::Int32:
        return yyjson_mut_sint(doc, load<std::int32_t>(src));
    case FieldKind::UInt32:
        return yyjson_mut_uint(doc, load<std::uint32_t>(src));
    case FieldKind::UInt64:
        return yyjson_mut_uint(doc, load<std::uint64_t>(src));
    case FieldKind::Float2:
        return numbers.operator()<float>(2);
    case FieldKind::Float3:
        return numbers.operator()<float>(3);
    case FieldKind::Float4:
    case FieldKind::Quat:
        return numbers.operator()<float>(4);
    case FieldKind::Double3:
        return numbers.operator()<double>(3);
    case FieldKind::Guid: {
        const std::string text = toString(load<Guid>(src));
        return yyjson_mut_strncpy(doc, text.data(), text.size());
    }
    case FieldKind::Entity: {
        const auto it = ids.find(load<Entity>(src).packed());
        return yyjson_mut_uint(doc, it == ids.end() ? 0 : it->second);
    }
    case FieldKind::String64: {
        const auto text = load<std::array<char, 64>>(src);
        const std::string_view view(text.data(), text.size());
        return yyjson_mut_strncpy(doc, text.data(), std::min(view.find('\0'), view.size()));
    }
    case FieldKind::Enum: {
        const auto value = load<std::uint32_t>(src);
        KAGAMI_ASSERT(value < field.enumInfo->values.size(),
                      "reflected enum value is out of range");
        return key(doc, field.enumInfo->values[value].name);
    }
    case FieldKind::Struct:
        return writeStruct(doc, *field.type, src, ids);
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
    return yyjson_mut_null(doc);
}

// NOLINTNEXTLINE(misc-no-recursion): nested schema structs; depth is bounded by the schema.
yyjson_mut_val* writeStruct(yyjson_mut_doc* doc, const TypeInfo& type,
                            std::span<const std::byte> src,
                            const std::map<std::uint64_t, std::uint64_t>& ids) {
    yyjson_mut_val* object = yyjson_mut_obj(doc);
    for (const FieldInfo& field : type.fields) {
        if (field.kind == FieldKind::Padding) {
            continue;
        }
        const std::span<const std::byte> bytes = src.subspan(field.offset, field.size);
        yyjson_mut_val* value = nullptr;
        if (field.count == 0) {
            value = writeElement(doc, field, bytes, ids);
        } else {
            value = yyjson_mut_arr(doc);
            const std::uint32_t size = elementSize(field);
            for (std::uint32_t i = 0; i < field.count; ++i) {
                yyjson_mut_arr_append(
                    value,
                    writeElement(doc, field, bytes.subspan(std::size_t{i} * size, size), ids));
            }
        }
        yyjson_mut_obj_add(object, key(doc, field.name), value);
    }
    return object;
}

std::span<std::byte> bytesOf(void* storage, const TypeInfo& type) {
    return {static_cast<std::byte*>(storage), type.size};
}

std::span<const std::byte> bytesOf(const void* storage, const TypeInfo& type) {
    return {static_cast<const std::byte*>(storage), type.size};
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
    yyjson_val* key = nullptr;
    yyjson_obj_iter iter = yyjson_obj_iter_with(components);
    while (components != nullptr && (key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const std::optional<std::uint32_t> id =
            findType(kComponents, {yyjson_get_str(key), yyjson_get_len(key)});
        if (!id) { // entityMask already rejected unknown names.
            return invalid(path + ".components." +
                               std::string(yyjson_get_str(key), yyjson_get_len(key)),
                           "unknown component");
        }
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

Result<Registry> parseCurrent(yyjson_val const* root) {
    Registry registry;
    if (auto read = readResources(yyjson_obj_get(root, "resources"), registry); !read) {
        return std::unexpected(read.error());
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
        if (!ids.emplace(yyjson_get_uint(yyjson_obj_get(item, "id")), entity).second) {
            return invalid(path + ".id", "duplicate entity id");
        }
        created.push_back(entity);
    }
    for (std::size_t i = 0; i < created.size(); ++i) {
        if (auto read = readComponents(yyjson_arr_get(entities, i), created[i], registry, ids,
                                       std::format("entities[{}]", i));
            !read) {
            return std::unexpected(read.error());
        }
    }
    return registry;
}

} // namespace

Result<Registry> parseSceneJson(std::string_view json) {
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
        if (name != "schema_version" && name != "resources" && name != "entities") {
            return invalid(std::string(name), "unknown top-level key");
        }
    }
    return parseCurrent(root);
}

std::string writeSceneJson(const Registry& registry) {
    json::MutDoc const doc(yyjson_mut_doc_new(nullptr));
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_doc_set_root(doc.get(), root);
    yyjson_mut_obj_add_uint(doc.get(), root, "schema_version", kSchemaVersion);
    const std::map<std::uint64_t, std::uint64_t> noIds;
    yyjson_mut_val* resources = yyjson_mut_obj(doc.get());
    for (std::uint32_t id = 0; id < kResourceCount; ++id) {
        const TypeInfo& info = *kResources[id].info;
        yyjson_mut_obj_add(
            resources, key(doc.get(), info.name),
            writeStruct(doc.get(), info, bytesOf(registry.resource(id), info), noIds));
    }
    yyjson_mut_obj_add_val(doc.get(), root, "resources", resources);

    const std::vector<Entity> entities = registry.entities();
    std::map<std::uint64_t, std::uint64_t> ids;
    for (std::size_t i = 0; i < entities.size(); ++i) {
        ids.emplace(entities[i].packed(), i + 1);
    }
    yyjson_mut_val* list = yyjson_mut_arr(doc.get());
    for (std::size_t i = 0; i < entities.size(); ++i) {
        yyjson_mut_val* item = yyjson_mut_obj(doc.get());
        yyjson_mut_obj_add_uint(doc.get(), item, "id", i + 1);
        yyjson_mut_val* components = yyjson_mut_obj(doc.get());
        for (std::uint32_t id = 0; id < kComponentCount; ++id) {
            const void* storage = registry.component(entities[i], id);
            if (storage == nullptr) {
                continue;
            }
            const TypeInfo& info = *kComponents[id].info;
            yyjson_mut_obj_add(components, key(doc.get(), info.name),
                               writeStruct(doc.get(), info, bytesOf(storage, info), ids));
        }
        yyjson_mut_obj_add_val(doc.get(), item, "components", components);
        yyjson_mut_arr_append(list, item);
    }
    yyjson_mut_obj_add_val(doc.get(), root, "entities", list);
    return json::write(doc.get());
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

// SPDX-License-Identifier: Apache-2.0
// JSON source scene writer (docs/data_model.md §3): the inverse of parseSceneJson, driven by the
// same reflection tables. Entity handles become dense scene ids in index order.

#include <kagami/core/assert.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <ranges>
#include <type_traits>
#include <vector>

namespace kagami::runtime {
namespace {

using reflect::FieldInfo;
using reflect::FieldKind;
using reflect::TypeInfo;

template <typename T>
T load(std::span<const std::byte> src) {
    T value{};
    std::memcpy(&value, src.data(), sizeof(T));
    return value;
}

yyjson_mut_val* key(yyjson_mut_doc* doc, std::string_view name) {
    return yyjson_mut_strn(doc, name.data(), name.size());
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
        return yyjson_mut_strncpy(doc, text.data(), textOf(text).size());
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
            const std::uint32_t size = reflect::elementSize(field);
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

std::span<const std::byte> bytesOf(const void* storage, const TypeInfo& type) {
    return {static_cast<const std::byte*>(storage), type.size};
}

} // namespace

std::string writeStructJson(const reflect::TypeInfo& type, std::span<const std::byte> bytes,
                            const SceneIds& ids) {
    KAGAMI_ASSERT(bytes.size() == type.size, "struct storage size mismatch");
    json::MutDoc const doc(yyjson_mut_doc_new(nullptr));
    yyjson_mut_val* root = writeStruct(doc.get(), type, bytes, ids.ids);
    yyjson_mut_doc_set_root(doc.get(), root);
    return json::write(doc.get(), YYJSON_WRITE_NOFLAG);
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

    // Scene ids are 1-based positions in the canonical entity order.
    std::map<std::uint64_t, std::uint64_t> ids;
    for (const Entity entity : registry.entities()) {
        ids.emplace(entity.packed(), ids.size() + 1);
    }
    yyjson_mut_val* list = yyjson_mut_arr(doc.get());
    for (const Entity entity : registry.entities()) {
        yyjson_mut_val* item = yyjson_mut_obj(doc.get());
        yyjson_mut_obj_add_uint(doc.get(), item, "id", ids.at(entity.packed()));
        yyjson_mut_val* components = yyjson_mut_obj(doc.get());
        for (std::uint32_t id = 0; id < kComponentCount; ++id) {
            const void* storage = registry.component(entity, id);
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
    return json::write(doc.get(), YYJSON_WRITE_PRETTY_TWO_SPACES) + '\n';
}

} // namespace kagami::runtime

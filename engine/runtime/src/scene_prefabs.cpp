// SPDX-License-Identifier: Apache-2.0
// Source-scene groups and prefab instances with overrides (RFC 0006 §2 F6).

#include "scene_prefabs.hpp"

#include "structure.hpp"
#include "validation.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

std::unexpected<Error> invalid(const std::string& path, std::string_view what) {
    return makeError(ErrorCode::InvalidArgument, std::format("{}: {}", path, what));
}

[[nodiscard]] std::string writeJsonValue(yyjson_val const* value) {
    const json::MutDoc doc(yyjson_mut_doc_new(nullptr));
    yyjson_mut_doc_set_root(doc.get(), yyjson_val_mut_copy(doc.get(), value));
    return json::write(doc.get(), YYJSON_WRITE_NOFLAG);
}

template <typename T, std::size_t N>
[[nodiscard]] Result<std::array<T, N>> readFixedNumbers(yyjson_val const* value,
                                                        const std::string& path) {
    if (!yyjson_is_arr(value) || yyjson_arr_size(value) != N) {
        return invalid(path, std::format("expected an array of {} numbers", N));
    }
    std::array<T, N> out{};
    for (std::size_t i = 0; i < N; ++i) {
        yyjson_val const* item = yyjson_arr_get(value, i);
        if (!yyjson_is_num(item)) {
            return invalid(path, "expected a number");
        }
        const double v = yyjson_get_num(item);
        if (!std::isfinite(v) || std::abs(v) > static_cast<double>(std::numeric_limits<T>::max())) {
            return invalid(path, "number out of range");
        }
        out[i] = static_cast<T>(v);
    }
    return out;
}

[[nodiscard]] std::optional<std::uint64_t> parsePositiveId(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    const auto [ptr, ec] =
        std::from_chars(std::to_address(text.begin()), std::to_address(text.end()), value);
    if (ec != std::errc{} || ptr != std::to_address(text.end()) || value == 0) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] std::optional<std::uint32_t> findComponent(std::string_view name) {
    for (std::uint32_t id = 0; id < kComponentCount; ++id) {
        if (kComponents[id].info->name == name) {
            return id;
        }
    }
    return std::nullopt;
}

[[nodiscard]] Result<SceneGroup> parseGroupEntry(yyjson_val const* item, const std::string& path) {
    if (!yyjson_is_obj(item)) {
        return invalid(path, "expected an object");
    }
    if (const auto extra = json::unknownKey(item, {"id", "name", "parent", "members"})) {
        return invalid(path + "." + *extra, "unknown key");
    }
    yyjson_val const* idVal = yyjson_obj_get(item, "id");
    if (!yyjson_is_uint(idVal) || yyjson_get_uint(idVal) == 0) {
        return invalid(path + ".id", "expected a positive integer");
    }
    SceneGroup group{.id = yyjson_get_uint(idVal)};
    if (yyjson_val const* nameVal = yyjson_obj_get(item, "name"); nameVal != nullptr) {
        if (!yyjson_is_str(nameVal)) {
            return invalid(path + ".name", "expected a string");
        }
        const std::string_view name(yyjson_get_str(nameVal), yyjson_get_len(nameVal));
        if (name.contains('\0')) {
            return invalid(path + ".name", "expected a string without NUL");
        }
        group.name = std::string(name);
    }
    if (yyjson_val const* parentVal = yyjson_obj_get(item, "parent"); parentVal != nullptr) {
        if (!yyjson_is_uint(parentVal)) {
            return invalid(path + ".parent", "expected an unsigned integer");
        }
        group.parent = yyjson_get_uint(parentVal);
    }
    if (yyjson_val const* membersVal = yyjson_obj_get(item, "members"); membersVal != nullptr) {
        if (!yyjson_is_arr(membersVal)) {
            return invalid(path + ".members", "expected an array of positive integers");
        }
        group.members.reserve(yyjson_arr_size(membersVal));
        for (std::size_t j = 0; j < yyjson_arr_size(membersVal); ++j) {
            yyjson_val const* member = yyjson_arr_get(membersVal, j);
            if (!yyjson_is_uint(member) || yyjson_get_uint(member) == 0) {
                return invalid(std::format("{}.members[{}]", path, j),
                               "expected a positive integer");
            }
            group.members.push_back(yyjson_get_uint(member));
        }
    }
    return group;
}

[[nodiscard]] Result<void>
validateGroupHierarchy(const std::vector<SceneGroup>& groups,
                       const std::map<std::uint64_t, std::uint64_t>& parentById) {
    for (std::size_t i = 0; i < groups.size(); ++i) {
        std::set<std::uint64_t> seen{groups[i].id};
        std::uint64_t current = groups[i].parent;
        while (current != 0) {
            const auto it = parentById.find(current);
            if (it == parentById.end()) {
                return invalid(std::format("groups[{}].parent", i),
                               std::format("no group with id {}", current));
            }
            if (!seen.insert(current).second) {
                return invalid(std::format("groups[{}].parent", i), "group parent cycle");
            }
            current = it->second;
        }
    }
    return {};
}

[[nodiscard]] Result<std::vector<SceneGroup>> parseGroups(yyjson_val const* groupsVal) {
    std::vector<SceneGroup> groups;
    if (groupsVal == nullptr) {
        return groups;
    }
    if (!yyjson_is_arr(groupsVal)) {
        return invalid("groups", "expected an array");
    }
    std::map<std::uint64_t, std::uint64_t> parentById;
    groups.reserve(yyjson_arr_size(groupsVal));
    for (std::size_t i = 0; i < yyjson_arr_size(groupsVal); ++i) {
        const std::string path = std::format("groups[{}]", i);
        auto group = parseGroupEntry(yyjson_arr_get(groupsVal, i), path);
        if (!group) {
            return std::unexpected(group.error());
        }
        if (!parentById.emplace(group->id, group->parent).second) {
            return invalid(path + ".id", "duplicate group id");
        }
        groups.push_back(std::move(*group));
    }
    if (auto valid = validateGroupHierarchy(groups, parentById); !valid) {
        return std::unexpected(valid.error());
    }
    return groups;
}

[[nodiscard]] Result<std::map<std::uint64_t, std::string>>
parseOverrides(yyjson_val const* overridesVal, const std::string& path) {
    std::map<std::uint64_t, std::string> out;
    if (overridesVal == nullptr) {
        return out;
    }
    if (!yyjson_is_obj(overridesVal)) {
        return invalid(path, "expected an object");
    }
    yyjson_val* key = nullptr;
    yyjson_obj_iter iter = yyjson_obj_iter_with(overridesVal);
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const std::string_view keyText(yyjson_get_str(key), yyjson_get_len(key));
        const std::string memberPath = std::format("{}.{}", path, keyText);
        const auto memberId = parsePositiveId(keyText);
        if (!memberId) {
            return invalid(memberPath, "expected a positive integer entity id key");
        }
        yyjson_val const* compMap = yyjson_obj_iter_get_val(key);
        if (!yyjson_is_obj(compMap)) {
            return invalid(memberPath, "expected an object of component overrides");
        }
        yyjson_val* compKey = nullptr;
        yyjson_obj_iter compIter = yyjson_obj_iter_with(compMap);
        while ((compKey = yyjson_obj_iter_next(&compIter)) != nullptr) {
            const std::string_view compName(yyjson_get_str(compKey), yyjson_get_len(compKey));
            const std::string compPath = std::format("{}.{}", memberPath, compName);
            if (!findComponent(compName)) {
                return invalid(compPath, "unknown component");
            }
            yyjson_val const* compVal = yyjson_obj_iter_get_val(compKey);
            if (!yyjson_is_obj(compVal) && !yyjson_is_null(compVal)) {
                return invalid(compPath, "expected a component object or null");
            }
        }
        if (!out.emplace(*memberId, writeJsonValue(compMap)).second) {
            return invalid(memberPath, "duplicate member override");
        }
    }
    return out;
}

[[nodiscard]] Result<void> parsePrefabTransform(yyjson_val const* item, const std::string& path,
                                                PrefabInstance& inst) {
    if (yyjson_val const* posVal = yyjson_obj_get(item, "position"); posVal != nullptr) {
        const auto pos = readFixedNumbers<double, 3>(posVal, path + ".position");
        if (!pos) {
            return std::unexpected(pos.error());
        }
        inst.position = {(*pos)[0], (*pos)[1], (*pos)[2]};
    }
    if (yyjson_val const* rotVal = yyjson_obj_get(item, "rotation"); rotVal != nullptr) {
        const auto rot = readFixedNumbers<float, 4>(rotVal, path + ".rotation");
        if (!rot) {
            return std::unexpected(rot.error());
        }
        inst.rotation = {(*rot)[0], (*rot)[1], (*rot)[2], (*rot)[3]};
    }
    if (yyjson_val const* scaleVal = yyjson_obj_get(item, "scale"); scaleVal != nullptr) {
        const auto scale = readFixedNumbers<float, 3>(scaleVal, path + ".scale");
        if (!scale) {
            return std::unexpected(scale.error());
        }
        inst.scale = {(*scale)[0], (*scale)[1], (*scale)[2]};
    }
    if (const auto valid = validated(
            Transform{.position = inst.position, .rotation = inst.rotation, .scale = inst.scale});
        !valid) {
        return invalid(path, valid.error().message);
    }
    return {};
}

[[nodiscard]] Result<PrefabInstance> parsePrefabEntry(yyjson_val const* item,
                                                      const std::string& path,
                                                      const std::set<std::uint64_t>& groupIds) {
    if (!yyjson_is_obj(item)) {
        return invalid(path, "expected an object");
    }
    if (const auto extra = json::unknownKey(item, {"id", "name", "prefab", "position", "rotation",
                                                   "scale", "group", "overrides"})) {
        return invalid(path + "." + *extra, "unknown key");
    }
    yyjson_val const* idVal = yyjson_obj_get(item, "id");
    if (!yyjson_is_uint(idVal) || yyjson_get_uint(idVal) == 0) {
        return invalid(path + ".id", "expected a positive integer");
    }
    PrefabInstance inst{.id = yyjson_get_uint(idVal)};
    if (yyjson_val const* nameVal = yyjson_obj_get(item, "name"); nameVal != nullptr) {
        if (!yyjson_is_str(nameVal)) {
            return invalid(path + ".name", "expected a string");
        }
        const std::string_view name(yyjson_get_str(nameVal), yyjson_get_len(nameVal));
        if (name.contains('\0')) {
            return invalid(path + ".name", "expected a string without NUL");
        }
        inst.name = std::string(name);
    }
    yyjson_val const* guidVal = yyjson_obj_get(item, "prefab");
    const std::optional<Guid> guid =
        yyjson_is_str(guidVal) ? parseGuid({yyjson_get_str(guidVal), yyjson_get_len(guidVal)})
                               : std::nullopt;
    if (!guid || guid->isNull()) {
        return invalid(path + ".prefab", "expected a non-null prefab GUID");
    }
    inst.prefab = *guid;
    if (auto tr = parsePrefabTransform(item, path, inst); !tr) {
        return std::unexpected(tr.error());
    }
    if (yyjson_val const* groupVal = yyjson_obj_get(item, "group"); groupVal != nullptr) {
        if (!yyjson_is_uint(groupVal)) {
            return invalid(path + ".group", "expected an unsigned integer");
        }
        inst.group = yyjson_get_uint(groupVal);
        if (inst.group != 0 && !groupIds.contains(inst.group)) {
            return invalid(path + ".group", std::format("no group with id {}", inst.group));
        }
    }
    auto overrides = parseOverrides(yyjson_obj_get(item, "overrides"), path + ".overrides");
    if (!overrides) {
        return std::unexpected(overrides.error());
    }
    inst.overridesJson = std::move(*overrides);
    return inst;
}

[[nodiscard]] Result<std::vector<PrefabInstance>>
parsePrefabs(yyjson_val const* prefabsVal, const std::vector<SceneGroup>& groups) {
    std::vector<PrefabInstance> prefabs;
    if (prefabsVal == nullptr) {
        return prefabs;
    }
    if (!yyjson_is_arr(prefabsVal)) {
        return invalid("prefabs", "expected an array");
    }
    std::set<std::uint64_t> groupIds;
    for (const SceneGroup& g : groups) {
        groupIds.insert(g.id);
    }
    std::set<std::uint64_t> prefabIds;
    prefabs.reserve(yyjson_arr_size(prefabsVal));
    for (std::size_t i = 0; i < yyjson_arr_size(prefabsVal); ++i) {
        const std::string path = std::format("prefabs[{}]", i);
        auto inst = parsePrefabEntry(yyjson_arr_get(prefabsVal, i), path, groupIds);
        if (!inst) {
            return std::unexpected(inst.error());
        }
        if (!prefabIds.insert(inst->id).second) {
            return invalid(path + ".id", "duplicate prefab instance id");
        }
        prefabs.push_back(std::move(*inst));
    }
    return prefabs;
}

/// Scales, rotates and translates `point` in double precision. Exact at identity rotation/scale.
[[nodiscard]] Vec3d placePoint(const Vec3d& origin, const Quat& rotation, const Vec3& scale,
                               const Vec3d& point) {
    const Vec3d scaled{point.x * static_cast<double>(scale.x),
                       point.y * static_cast<double>(scale.y),
                       point.z * static_cast<double>(scale.z)};
    if (rotation == Quat{}) {
        return origin + scaled;
    }
    const auto crossD = [](const Vec3d& a, const Vec3d& b) {
        return Vec3d{(a.y * b.z) - (a.z * b.y), (a.z * b.x) - (a.x * b.z),
                     (a.x * b.y) - (a.y * b.x)};
    };
    const Vec3d u{rotation.x, rotation.y, rotation.z};
    const Vec3d half = crossD(u, scaled);
    const Vec3d t{2.0 * half.x, 2.0 * half.y, 2.0 * half.z};
    const Vec3d turned = crossD(u, t);
    const double w = rotation.w;
    return origin + scaled + Vec3d{w * t.x, w * t.y, w * t.z} + turned;
}

void remapEntities(std::uint32_t componentId, void* storage, std::span<const Entity> created) {
    const reflect::TypeInfo& info = *kComponents[componentId].info;
    const std::span bytes(static_cast<std::byte*>(storage), info.size);
    for (const reflect::FieldInfo& field : info.fields) {
        if (field.kind != reflect::FieldKind::Entity) {
            continue;
        }
        Entity entity;
        std::memcpy(&entity, bytes.subspan(field.offset).data(), sizeof(entity));
        if (entity.isValid()) {
            entity = created[entity.index()];
            std::memcpy(bytes.subspan(field.offset).data(), &entity, sizeof(entity));
        }
    }
}

void transformMember(Registry& registry, Entity entity, const Vec3d& origin, const Quat& rotation,
                     const Vec3& scale) {
    if (auto* transform = registry.get<Transform>(entity); transform != nullptr) {
        transform->position = placePoint(origin, rotation, scale, transform->position);
        transform->rotation = normalize(rotation * transform->rotation);
        transform->scale = {transform->scale.x * scale.x, transform->scale.y * scale.y,
                            transform->scale.z * scale.z};
        if (auto* previous = registry.get<PreviousTransform>(entity); previous != nullptr) {
            previous->value = *transform;
        }
    }
    if (auto* joint = registry.get<Joint>(entity); joint != nullptr && !joint->b.isValid()) {
        joint->anchorB = placePoint(origin, rotation, scale, joint->anchorB);
        joint->axisB = rotate(rotation, joint->axisB);
        joint->normalB = rotate(rotation, joint->normalB);
    }
    if (auto* rig = registry.get<CameraRig>(entity); rig != nullptr) {
        const Vec3d a = placePoint(origin, rotation, scale, rig->boundsMin);
        const Vec3d b = placePoint(origin, rotation, scale, rig->boundsMax);
        rig->boundsMin = {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)};
        rig->boundsMax = {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)};
    }
    if (auto* agent = registry.get<NavAgent>(entity); agent != nullptr) {
        agent->goal = placePoint(origin, rotation, scale, agent->goal);
        agent->replan = 0;
    }
}

[[nodiscard]] Result<void> applyOverrides(Registry& registry, const PrefabInstance& inst,
                                          const SceneIds& memberIds, std::size_t prefabIndex) {
    for (const auto& [memberId, overrideText] : inst.overridesJson) {
        const auto found = memberIds.entities.find(memberId);
        if (found == memberIds.entities.end()) {
            return invalid(std::format("prefabs[{}].overrides.{}", prefabIndex, memberId),
                           std::format("no entity with id {} in prefab", memberId));
        }
        const Entity target = found->second;
        const auto doc = json::read(overrideText);
        if (!doc) {
            return std::unexpected(doc.error());
        }
        yyjson_val const* compMap = yyjson_doc_get_root(doc->get());
        yyjson_val* compKey = nullptr;
        yyjson_obj_iter iter = yyjson_obj_iter_with(compMap);
        while ((compKey = yyjson_obj_iter_next(&iter)) != nullptr) {
            const std::string_view compName(yyjson_get_str(compKey), yyjson_get_len(compKey));
            const auto compId = findComponent(compName);
            KAGAMI_ASSERT(compId.has_value(), "parseOverrides() rejects unknown component names");
            yyjson_val const* compVal = yyjson_obj_iter_get_val(compKey);
            if (yyjson_is_null(compVal)) {
                registry.remove(target, *compId);
                continue;
            }
            const reflect::TypeInfo& info = *kComponents[*compId].info;
            void* storage = registry.add(target, *compId);
            const std::span<std::byte> bytes(static_cast<std::byte*>(storage), info.size);
            if (auto read = readStructJson(info, writeJsonValue(compVal), bytes, memberIds);
                !read) {
                return invalid(
                    std::format("prefabs[{}].overrides.{}.{}", prefabIndex, memberId, compName),
                    read.error().message);
            }
        }
    }
    return {};
}

} // namespace

Result<SceneSourceMetadata> parseSceneMetadataFromRoot(yyjson_val const* root) {
    auto groups = parseGroups(yyjson_obj_get(root, "groups"));
    if (!groups) {
        return std::unexpected(groups.error());
    }
    auto prefabs = parsePrefabs(yyjson_obj_get(root, "prefabs"), *groups);
    if (!prefabs) {
        return std::unexpected(prefabs.error());
    }
    return SceneSourceMetadata{.groups = std::move(*groups), .prefabs = std::move(*prefabs)};
}

Result<SceneSourceMetadata> parseSceneMetadata(std::string_view json) {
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
    return parseSceneMetadataFromRoot(root);
}

namespace {

/// Of the entities of a prefab in their order, from its own ids and what its instances made.
[[nodiscard]] std::vector<MemberPath> memberPaths(const Registry& prefab, const SceneIds& directIds,
                                                  const std::vector<ExpandedPrefab>& nested) {
    std::vector<MemberPath> bySlot(prefab.slotCount());
    for (const auto& [id, entity] : directIds.entities) {
        bySlot[entity.index()] = {id};
    }
    for (const ExpandedPrefab& each : nested) {
        for (std::size_t i = 0; i < each.entities.size(); ++i) {
            MemberPath& path = bySlot[each.entities[i].index()];
            path = {each.instance};
            path.insert(path.end(), each.paths[i].begin(), each.paths[i].end());
        }
    }
    std::vector<MemberPath> paths;
    paths.reserve(prefab.size());
    for (const Entity entity : prefab.entities()) {
        paths.push_back(std::move(bySlot[entity.index()]));
    }
    return paths;
}

[[nodiscard]] Result<void> instantiatePrefab(Registry& registry, const PrefabInstance& inst,
                                             const Registry& prefab,
                                             const SceneIds& prefabDirectIds,
                                             const std::vector<ExpandedPrefab>& nested,
                                             std::size_t prefabIndex, const std::string& path,
                                             std::vector<ExpandedPrefab>* expanded) {
    if (registry.size() + prefab.size() > kMaxEntities) {
        return makeError(ErrorCode::OutOfMemory,
                         std::format("prefabs fill a world up to {} entities", kMaxEntities));
    }
    std::vector<Entity> created(prefab.slotCount());
    std::vector<Entity> appended;
    appended.reserve(prefab.size());
    for (const Entity source : prefab.entities()) {
        const ComponentMask mask = prefab.mask(source);
        const Entity dst = registry.create(mask);
        created[source.index()] = dst;
        appended.push_back(dst);
        for (std::uint32_t id = 0; id < kComponentCount; ++id) {
            if ((mask & (ComponentMask{1} << id)) != 0) {
                std::memcpy(registry.component(dst, id), prefab.component(source, id),
                            kComponents[id].info->size);
            }
        }
    }
    SceneIds memberIds;
    for (const auto& [sceneId, prefabEntity] : prefabDirectIds.entities) {
        memberIds.add(sceneId, created[prefabEntity.index()]);
    }
    for (const Entity dst : appended) {
        for (std::uint32_t id = 0; id < kComponentCount; ++id) {
            if (void* storage = registry.component(dst, id); storage != nullptr) {
                remapEntities(id, storage, created);
            }
        }
    }
    // Overrides are in the space of the prefab, so they move with the instance.
    if (auto applied = applyOverrides(registry, inst, memberIds, prefabIndex); !applied) {
        return applied;
    }
    const Quat rotation = normalize(inst.rotation);
    for (const Entity dst : appended) {
        transformMember(registry, dst, inst.position, rotation, inst.scale);
    }
    for (const Entity dst : appended) {
        if (auto valid = validateEntity(registry, dst); !valid) {
            return invalid(path, valid.error().message);
        }
    }
    if (expanded != nullptr) {
        expanded->push_back({.instance = inst.id,
                             .entities = std::move(appended),
                             .paths = memberPaths(prefab, prefabDirectIds, nested),
                             .members = std::move(memberIds)});
    }
    return {};
}

} // namespace

// NOLINTNEXTLINE(misc-no-recursion): bounded by kMaxPrefabDepth (8) and cycle detection.
Result<void> expandPrefabs(Registry& registry, const std::vector<PrefabInstance>& prefabs,
                           const PrefabResolver& resolver, std::vector<Guid>& stack,
                           std::vector<ExpandedPrefab>* expanded) {
    for (std::size_t pi = 0; pi < prefabs.size(); ++pi) {
        const PrefabInstance& inst = prefabs[pi];
        const std::string path = std::format("prefabs[{}]", pi);
        if (std::ranges::contains(stack, inst.prefab)) {
            return invalid(path, std::format("prefab cycle detected: {}", toString(inst.prefab)));
        }
        if (stack.size() >= kMaxPrefabDepth) {
            return invalid(path,
                           std::format("prefab nesting exceeds maximum depth {}", kMaxPrefabDepth));
        }
        auto prefabText = resolver(inst.prefab);
        if (!prefabText) {
            return makeError(prefabText.error().code,
                             std::format("{}: failed to resolve prefab {}: {}", path,
                                         toString(inst.prefab), prefabText.error().message));
        }
        SceneIds prefabDirectIds;
        std::vector<ExpandedPrefab> nested;
        stack.push_back(inst.prefab);
        auto parsed = parseSceneWithStack(*prefabText, resolver, stack, &prefabDirectIds,
                                          expanded != nullptr ? &nested : nullptr);
        stack.pop_back();
        if (!parsed) {
            return makeError(
                parsed.error().code,
                std::format("{} ({}): {}", path, toString(inst.prefab), parsed.error().message));
        }
        if (auto added = instantiatePrefab(registry, inst, *parsed, prefabDirectIds, nested, pi,
                                           path, expanded);
            !added) {
            return added;
        }
    }
    return {};
}

} // namespace kagami::runtime

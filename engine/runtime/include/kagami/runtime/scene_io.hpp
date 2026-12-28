// SPDX-License-Identifier: Apache-2.0
#pragma once

// Scene formats (Charter §19.3, docs/data_model.md §3). Source scenes are JSON at
// kSchemaVersion (older versions are migrated on read), validated field by field against the
// generated reflection. Cooked scenes are binary: a header plus the registry's canonical stream,
// so loading restores entity handles exactly. The runtime loads cooked scenes only; the JSON
// path serves the cooker and agent tooling.

#include <kagami/core/error.hpp>
#include <kagami/core/reflection.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/ecs.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::runtime {

/// Parses a source scene, migrating older schema versions first. Entities are created in file
/// order; entity fields refer to scene-local ids.
[[nodiscard]] Result<Registry> parseSceneJson(std::string_view json);
/// Canonical source scene at kSchemaVersion: entities in index order with ids renumbered from 1,
/// every field written, components in schema order.
[[nodiscard]] std::string writeSceneJson(const Registry& registry);

/// The ids of a source scene by entity and back.
struct SceneIds {
    std::map<std::uint64_t, Entity, std::less<>> entities;
    std::map<std::uint64_t, std::uint64_t> ids; ///< By Entity::packed().

    void add(std::uint64_t id, Entity entity) {
        entities.insert_or_assign(id, entity);
        ids.insert_or_assign(entity.packed(), id);
    }
    void remove(std::uint64_t id) {
        if (const auto found = entities.find(id); found != entities.end()) {
            ids.erase(found->second.packed());
            entities.erase(found);
        }
    }
};
/// Overwrites the fields given in `json` (an object in scene-file form of the struct `type`) in
/// `bytes`, which hold `type.size` bytes; other fields keep their value. Entity fields accept
/// 0 and the ids of `ids`. Fails on unknown fields or bad values, possibly after writing some of
/// them.
[[nodiscard]] Result<void> readStructJson(const reflect::TypeInfo& type, std::string_view json,
                                          std::span<std::byte> bytes, const SceneIds& ids = {});
/// The struct `type` stored in `bytes` as a scene-file JSON object (an entity without an id as 0).
[[nodiscard]] std::string writeStructJson(const reflect::TypeInfo& type,
                                          std::span<const std::byte> bytes,
                                          const SceneIds& ids = {});
/// Path `name` of a camera-path file (docs/geometry.md §2): an object of named paths, each an
/// array of Camera objects in scene-file form, or an array of such arrays, which are concatenated
/// in order. Fields a camera leaves out keep their Camera defaults.
[[nodiscard]] Result<std::vector<Camera>> readCameraPath(std::string_view json,
                                                         std::string_view name);
/// Upgrades a source scene document to kSchemaVersion in place (scene_migrations.cpp).
/// `json` is the whole document; returns the migrated document text.
[[nodiscard]] Result<std::string> migrateSceneJson(std::string_view json);

[[nodiscard]] std::vector<std::byte> writeCookedScene(const Registry& registry);
[[nodiscard]] Result<Registry> readCookedScene(std::span<const std::byte> bytes);

} // namespace kagami::runtime

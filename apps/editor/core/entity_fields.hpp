// SPDX-License-Identifier: Apache-2.0
#pragma once

// The entities that a component names, in its bytes.

#include <kagami/core/reflection.hpp>
#include <kagami/runtime/ecs.hpp>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>

namespace kagami::editor {

struct ByIndex {
    bool operator()(runtime::Entity a, runtime::Entity b) const { return a.packed() < b.packed(); }
};

/// Puts `to(entity)` in place of each entity that the struct names.
void mapEntities(const reflect::TypeInfo& type, std::span<std::byte> value, const auto& to) {
    for (const reflect::FieldInfo& field : type.fields) {
        if (field.kind == reflect::FieldKind::Entity) {
            runtime::Entity entity;
            std::memcpy(&entity, &value[field.offset], sizeof(entity));
            if (entity.isValid()) {
                entity = to(entity);
                std::memcpy(&value[field.offset], &entity, sizeof(entity));
            }
        }
    }
}

/// Names none if the struct names an entity that is `gone`; true if it did. Both of a joint, like
/// the world does it: to hold on to none means to hold on to the world.
bool clearEntities(const reflect::TypeInfo& type, std::span<std::byte> value, const auto& gone) {
    bool any = false;
    mapEntities(type, value, [&](runtime::Entity entity) {
        any = any || gone(entity);
        return entity;
    });
    if (any) {
        mapEntities(type, value, [](runtime::Entity) { return runtime::Entity{}; });
    }
    return any;
}

} // namespace kagami::editor

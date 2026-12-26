// SPDX-License-Identifier: Apache-2.0
// UI bindings to component fields, script state and script handlers.
#include "physics_sync.hpp"
#include "script_host.hpp"

#include <kagami/runtime/world.hpp>

#include <lua.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <memory>
#include <span>
#include <string_view>

namespace kagami::runtime {
namespace {

struct ComponentField {
    std::uint32_t component;
    const reflect::FieldInfo* field;
};

[[nodiscard]] Result<ComponentField> uiField(std::string_view key) {
    const auto dot = key.find('.');
    const auto id = componentNamed(key.substr(0, dot));
    if (dot != std::string_view::npos && id != kNoTypeId) {
        const auto fields = kComponents[id].info->fields;
        const auto found =
            std::ranges::find(fields, key.substr(dot + 1), &reflect::FieldInfo::name);
        if (found != fields.end() && found->count == 0) {
            return ComponentField{.component = id, .field = std::addressof(*found)};
        }
    }
    return makeError(ErrorCode::NotFound, std::format("no scalar ECS field named '{}'", key));
}

[[nodiscard]] Result<std::size_t> scriptSlot(std::string_view key) {
    if (key.size() != 1 || key.front() < '1' || key.front() > '8') {
        return makeError(ErrorCode::InvalidArgument, "Luau UI binding requires a slot from 1 to 8");
    }
    return static_cast<std::size_t>(key.front() - '1');
}

[[nodiscard]] Result<Entity> uiEntity(const Registry& registry, std::string_view name) {
    Entity result;
    bool ambiguous = false;
    if (!name.empty()) {
        registry.each<const Name>([&](Entity entity, const Name& candidate) {
            if (!ambiguous && textOf(candidate.value) == name) {
                ambiguous = result.isValid();
                result = entity;
            }
        });
    }
    if (ambiguous) {
        return makeError(ErrorCode::InvalidArgument, std::format("ambiguous UI entity '{}'", name));
    }
    if (!result.isValid()) {
        return makeError(ErrorCode::NotFound, std::format("no UI entity named '{}'", name));
    }
    return result;
}

} // namespace

Result<UiValue> ScriptHost::readUiValue(const Registry& registry, Entity entity,
                                        UiBindingSource source, std::string_view key) {
    if (source == UiBindingSource::Luau) {
        const auto slot = scriptSlot(key);
        if (!slot) {
            return std::unexpected(slot.error());
        }
        const auto* state = registry.get<ScriptState>(entity);
        if (state == nullptr || registry.get<Script>(entity) == nullptr) {
            return makeError(ErrorCode::NotFound, "UI entity has no Script and ScriptState");
        }
        const double value = state->values[*slot];
        if (!(std::abs(value) <= std::numeric_limits<float>::max())) {
            return makeError(ErrorCode::InvalidArgument, "Luau UI value is not a finite float");
        }
        return UiValue{static_cast<float>(value)};
    }
    const auto member = uiField(key);
    if (!member) {
        return std::unexpected(member.error());
    }
    const auto* component =
        static_cast<const std::byte*>(registry.component(entity, member->component));
    if (component == nullptr) {
        return makeError(ErrorCode::NotFound, std::format("UI entity has no field '{}'", key));
    }
    const auto bytes = std::span(component, kComponents[member->component].info->size)
                           .subspan(member->field->offset, member->field->size);
    if (member->field->kind == reflect::FieldKind::Float) {
        float value = 0.0F;
        std::memcpy(&value, bytes.data(), sizeof(value));
        return UiValue{value};
    }
    if (member->field->kind == reflect::FieldKind::String64) {
        std::string chars(bytes.size(), '\0');
        std::memcpy(chars.data(), bytes.data(), bytes.size());
        chars.resize(strnlen(chars.data(), chars.size()));
        return UiValue{std::move(chars)};
    }
    return makeError(ErrorCode::Unsupported, std::format("unsupported UI field type '{}'", key));
}

Result<void> ScriptHost::writeUiValue(Registry& registry, EntityPhysics& physics,
                                      const SetUiValue& command) {
    float value = 0.0F;
    if (const auto* numeric = std::get_if<float>(&command.value);
        numeric != nullptr && std::isfinite(*numeric)) {
        value = *numeric;
    } else if (const auto* flag = std::get_if<bool>(&command.value)) {
        value = *flag ? 1.0F : 0.0F;
    } else {
        return makeError(ErrorCode::InvalidArgument,
                         "writable UI fields require a finite number or toggle");
    }
    if (command.source == UiBindingSource::Luau) {
        const auto slot = scriptSlot(command.key);
        if (!slot) {
            return std::unexpected(slot.error());
        }
        auto* state = registry.get<ScriptState>(command.entity);
        if (state == nullptr || registry.get<Script>(command.entity) == nullptr) {
            return makeError(ErrorCode::NotFound, "UI entity has no Script and ScriptState");
        }
        state->values[*slot] = static_cast<double>(value);
        return {};
    }
    const auto member = uiField(command.key);
    if (!member) {
        return std::unexpected(member.error());
    }
    if (member->field->kind != reflect::FieldKind::Float || !writable(member->component)) {
        return makeError(ErrorCode::Unsupported,
                         std::format("UI field '{}' is read-only", command.key));
    }
    void* component = registry.component(command.entity, member->component);
    if (component == nullptr) {
        return makeError(ErrorCode::NotFound,
                         std::format("UI entity has no field '{}'", command.key));
    }
    const auto size = kComponents[member->component].info->size;
    std::array<std::byte, kMaxComponentBytes> bytes{};
    std::memcpy(bytes.data(), component, size);
    std::memcpy(std::span(bytes).subspan(member->field->offset).data(), &value, sizeof(value));
    if (auto valid = validateWrite(registry, command.entity, member->component, bytes.data());
        !valid) {
        return std::unexpected(valid.error());
    }
    std::memcpy(component, bytes.data(), size);
    if (member->component == kComponentId<Joint>) {
        syncJoint(physics, registry, command.entity);
    }
    return {};
}

Result<void> ScriptHost::invoke(const ScriptWorld& world, const CallUiScript& command) {
    const auto* script = world.registry->get<Script>(command.entity);
    if (script == nullptr) {
        return makeError(ErrorCode::NotFound, "UI handler entity has no Script");
    }
    if (!validScriptName(command.function)) {
        return makeError(ErrorCode::InvalidArgument, "invalid UI handler name");
    }
    world_ = &world;
    beginHandler(command.entity);
    auto error = call(nameOf(*script), [&](lua_State* thread) {
        lua_rawgetfield(thread, LUA_GLOBALSINDEX, command.function.c_str());
        if (!lua_isfunction(thread, -1)) {
            lua_pushfstring(thread, "defines no %s(self) function", command.function.c_str());
            return false;
        }
        lua_pushnumber(thread, static_cast<double>(command.entity.packed()));
        return lua_pcall(thread, 1, 0, 0) == LUA_OK;
    });
    if (!error) {
        commitHandler();
    }
    world_ = nullptr;
    if (error) {
        return makeError(ErrorCode::InvalidArgument, std::move(*error));
    }
    return {};
}

Result<UiValue> World::readUiValue(UiBindingSource source, std::string_view entity,
                                   std::string_view key) const {
    if (source == UiBindingSource::App) {
        return makeError(ErrorCode::InvalidArgument, "the world has no values of the application");
    }
    return uiEntity(registry_, entity).and_then([&](Entity resolved) {
        return ScriptHost::readUiValue(registry_, resolved, source, key);
    });
}

Result<void> World::writeUiValue(UiBindingSource source, std::string_view entity,
                                 std::string_view key, const UiValue& value) {
    if (source == UiBindingSource::App) {
        return makeError(ErrorCode::InvalidArgument, "the world has no values of the application");
    }
    return uiEntity(registry_, entity).and_then([&](Entity resolved) {
        return apply(SetUiValue{.entity = resolved,
                                .source = source,
                                .key = std::string(key),
                                .value = value})
            .transform([](const CommandResult&) {});
    });
}

Result<void> World::callUiScript(std::string_view target) {
    const auto dot = target.rfind('.');
    if (dot == std::string_view::npos) {
        return makeError(ErrorCode::InvalidArgument, "UI handler target must be entity.function");
    }
    return uiEntity(registry_, target.substr(0, dot)).and_then([&](Entity resolved) {
        return apply(CallUiScript{.entity = resolved,
                                  .function = std::string(target.substr(dot + 1))})
            .transform([](const CommandResult&) {});
    });
}

} // namespace kagami::runtime

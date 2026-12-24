// SPDX-License-Identifier: Apache-2.0
// Scripts, their messages, prefabs, levels and animation graphs (docs/gameplay.md §3 to §6).
#include "tools.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>

namespace kagami::agent_mcp {
namespace {

using runtime::cooked::AssetType;

/// The asset that a string names: its GUID, or its name in the manifest if it is the only one of
/// `type`.
[[nodiscard]] std::optional<Guid> assetNamed(const runtime::Manifest& manifest, AssetType type,
                                             std::string_view text) {
    if (const auto guid = parseGuid(text)) {
        return guid;
    }
    std::optional<Guid> found;
    for (const runtime::cooked::ManifestEntry& entry : manifest.entries) {
        if (entry.type == type && runtime::Manifest::nameOf(entry) == text) {
            if (found) {
                return std::nullopt;
            }
            found = entry.guid;
        }
    }
    return found;
}

/// The values of an array of up to 8 numbers; the rest are 0.
[[nodiscard]] std::optional<runtime::ScriptState> stateOf(yyjson_val const* value) {
    runtime::ScriptState state{};
    if (!yyjson_is_arr(value) || yyjson_arr_size(value) > state.values.size()) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < yyjson_arr_size(value); ++i) {
        yyjson_val const* item = yyjson_arr_get(value, i);
        if (!yyjson_is_num(item)) {
            return std::nullopt;
        }
        state.values.at(i) = yyjson_get_num(item);
    }
    return state;
}

/// The names of `items`, for a message that says what exists.
[[nodiscard]] std::string listed(const auto& items, auto name) {
    std::string out;
    for (const auto& item : items) {
        out += (out.empty() ? "" : ", ") + std::invoke(name, item);
    }
    return out;
}

/// Sets the members of `values` in `component` by their names in `graph`.
[[nodiscard]] Result<void> setParameters(yyjson_val const* values,
                                         const runtime::MotionGraph& graph,
                                         runtime::AnimationGraph& component) {
    yyjson_obj_iter iter = yyjson_obj_iter_with(values);
    while (yyjson_val* key = yyjson_obj_iter_next(&iter)) {
        const std::string_view name(yyjson_get_str(key), yyjson_get_len(key));
        yyjson_val const* value = yyjson_obj_iter_get_val(key);
        const auto parameter = graph.findParameter(name);
        if (!parameter || !yyjson_is_num(value)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("parameters are numbers named {}; got \"{}\"",
                                         listed(graph.parameters, std::identity{}), name));
        }
        component.parameters.at(*parameter) = static_cast<float>(yyjson_get_num(value));
    }
    return {};
}

} // namespace

ToolOutput Session::loadScript(const ToolCall& call) {
    const auto name = json::string(call.args, "name");
    const auto source = json::string(call.args, "source");
    if (!name || !source) {
        return toolError("script_load needs a name and a source");
    }
    auto applied =
        apply(runtime::SetScript{.name = std::string(*name), .source = std::string(*source)});
    if (!applied) {
        return toolError(applied.error().message);
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_uint(doc.get(), root, "scripts", targets_.world->scripts().size());
    return toolResult(doc.get(), root);
}

ToolOutput Session::scriptErrors() const {
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* list = yyjson_mut_arr(doc.get());
    for (const runtime::ScriptError& error : targets_.world->scriptErrors()) {
        yyjson_mut_val* item = yyjson_mut_obj(doc.get());
        yyjson_mut_obj_add_uint(doc.get(), item, "tick", error.tick);
        yyjson_mut_obj_add_uint(doc.get(), item, "id", error.entity.packed());
        yyjson_mut_obj_add_strncpy(doc.get(), item, "message", error.message.data(),
                                   error.message.size());
        yyjson_mut_arr_append(list, item);
    }
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_val(doc.get(), root, "errors", list);
    return toolResult(doc.get(), root);
}

ToolOutput Session::spawnPrefab(const ToolCall& call) {
    const auto text = json::string(call.args, "prefab");
    const auto prefab =
        text ? assetNamed(targets_.assets->manifest(), AssetType::Scene, *text) : std::nullopt;
    if (!prefab) {
        return toolError("prefab must be the GUID or the unique name of one (see scene_describe)");
    }
    runtime::SpawnPrefab command{.prefab = *prefab};
    if (yyjson_obj_get(call.args, "position") != nullptr) {
        const auto p = json::numbers<3>(call.args, "position");
        if (!p) {
            return toolError("position must be 3 numbers");
        }
        command.position = {(*p)[0], (*p)[1], (*p)[2]};
    }
    if (yyjson_obj_get(call.args, "rotation") != nullptr) {
        const auto q = json::numbers<4>(call.args, "rotation");
        if (!q) {
            return toolError("rotation must be a quaternion [x,y,z,w]");
        }
        command.rotation = {static_cast<float>((*q)[0]), static_cast<float>((*q)[1]),
                            static_cast<float>((*q)[2]), static_cast<float>((*q)[3])};
    }
    if (yyjson_obj_get(call.args, "name") != nullptr) {
        const auto name = json::string(call.args, "name");
        if (!name) {
            return toolError("name must be a string");
        }
        command.name = std::string(*name);
    }
    if (yyjson_val const* state = yyjson_obj_get(call.args, "state"); state != nullptr) {
        command.state = stateOf(state);
        if (!command.state) {
            return toolError("state must be an array of at most 8 numbers");
        }
    }
    return idResult(apply(command));
}

ToolOutput Session::loadLevel(const ToolCall& call) {
    const auto text = json::string(call.args, "scene");
    const auto scene =
        text ? assetNamed(targets_.assets->manifest(), AssetType::Scene, *text) : std::nullopt;
    if (!scene) {
        return toolError("scene must be the GUID or the unique name of a prefab of scene_describe");
    }
    runtime::LoadLevel command{.scene = *scene};
    yyjson_val const* keep = yyjson_obj_get(call.args, "keep");
    for (std::size_t i = 0; i < yyjson_arr_size(keep); ++i) {
        const auto entity = entityNamed(yyjson_arr_get(keep, i), targets_.world->registry());
        if (!entity) {
            return toolError(entity.error().message);
        }
        command.keep.push_back(*entity);
    }
    return idResult(apply(command));
}

ToolOutput Session::animate(const ToolCall& call) {
    const runtime::Registry& registry = targets_.world->registry();
    const auto entity = entityNamed(yyjson_obj_get(call.args, "id"), registry);
    if (!entity) {
        return toolError(entity.error().message);
    }
    const auto* current = registry.get<runtime::AnimationGraph>(*entity);
    runtime::AnimationGraph next = current != nullptr ? *current : runtime::AnimationGraph{};
    if (yyjson_obj_get(call.args, "graph") != nullptr) {
        const auto text = json::string(call.args, "graph");
        const auto guid =
            text ? assetNamed(targets_.assets->manifest(), AssetType::MotionGraph, *text)
                 : std::nullopt;
        if (!guid) {
            return toolError("graph must be the GUID or the unique name of one of scene_describe");
        }
        if (*guid != next.graph) {
            next = {.graph = *guid, .rootMotion = next.rootMotion};
        }
    } else if (current == nullptr) {
        return toolError("the entity has no AnimationGraph; name a graph of scene_describe");
    }
    if (yyjson_val const* root = yyjson_obj_get(call.args, "root_motion"); root != nullptr) {
        next.rootMotion = yyjson_get_bool(root) ? 1 : 0;
    }
    if (targets_.world->library() == nullptr) {
        return toolError("this host has no cooked assets for the simulation");
    }
    const auto graph = targets_.world->library()->motionGraph(next.graph);
    if (!graph) {
        return toolError(graph.error().message);
    }
    if (auto set = setParameters(yyjson_obj_get(call.args, "parameters"), **graph, next); !set) {
        return toolError(set.error().message);
    }
    if (yyjson_obj_get(call.args, "state") != nullptr) {
        const auto state = (*graph)->findState(json::string(call.args, "state").value_or(""));
        if (!state) {
            return toolError(
                std::format("the states of the graph are {}",
                            listed((*graph)->states, &runtime::MotionGraph::State::name)));
        }
        runtime::enterState(next, **graph, *state, 0.0F);
    }
    return idResult(apply(runtime::SetAnimationGraph{.entity = *entity, .graph = next}));
}

ToolOutput Session::playMusic(const ToolCall& call) {
    runtime::SetMusic command{.state = std::string(json::string(call.args, "state").value_or(""))};
    if (yyjson_obj_get(call.args, "music") != nullptr) {
        const auto text = json::string(call.args, "music");
        const auto guid =
            text ? assetNamed(targets_.assets->manifest(), AssetType::Music, *text) : std::nullopt;
        if (!guid) {
            return toolError("music must be the GUID or the unique name of one of scene_describe");
        }
        const auto piece = targets_.assets->loadMusic(*guid);
        if (!piece) {
            return toolError(piece.error().message);
        }
        if (piece->find(command.state) == nullptr) {
            return toolError(std::format("the states of the music are {}",
                                         listed(piece->states, &runtime::MusicPiece::State::name)));
        }
        command.asset = *guid;
    }
    return idResult(apply(command));
}

ToolOutput Session::sendMessage(const ToolCall& call) {
    const auto entity = entityNamed(yyjson_obj_get(call.args, "id"), targets_.world->registry());
    if (!entity) {
        return toolError(entity.error().message);
    }
    const auto name = json::string(call.args, "name");
    if (!name) {
        return toolError("script_send needs the name of the message");
    }
    runtime::SendMessage command{.entity = *entity, .name = std::string(*name)};
    for (const auto& [key, field] :
         {std::pair{"value", &command.value}, std::pair{"delay", &command.delay}}) {
        if (yyjson_obj_get(call.args, key) != nullptr) {
            const auto number = json::number(call.args, key);
            if (!number) {
                return toolError(std::format("{} must be a number", key));
            }
            *field = *number;
        }
    }
    return idResult(apply(command));
}

} // namespace kagami::agent_mcp

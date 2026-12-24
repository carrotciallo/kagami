// SPDX-License-Identifier: Apache-2.0
// Luau access to animation graphs (docs/gameplay.md §6.2).
#include "animate.hpp"
#include "physics_sync.hpp"
#include "script_host.hpp"

#include <lua.h>
#include <lualib.h>

#include <cmath>
#include <cstring>
#include <iterator>
#include <ranges>
#include <span>
#include <string>
#include <string_view>

namespace kagami::runtime {

int ScriptHost::luaAnimate(lua_State* state) {
    ScriptHost& host = hostOf(state);
    const Entity entity = entityArgument(state, 1);
    charge(state, 1 + host.writes_.size()); // current() scans the pending writes.
    constexpr std::uint32_t kGraph = kComponentId<AnimationGraph>;
    const std::byte* bytes = host.current(entity, kGraph);
    if (bytes == nullptr) {
        luaL_error(state, "entity has no AnimationGraph");
    }
    AnimationGraph component;
    std::memcpy(&component, bytes, sizeof(component));
    const MotionGraph& graph = *host.world_->physics->library->findMotionGraph(component.graph);
    std::optional<std::uint32_t> next;
    readMembers(state, 2, "animate takes a table", [&](std::string_view key, int value) {
        if (key == "state") {
            next = graph.findState(luaL_checkstring(state, value));
            if (!next) {
                luaL_error(state, "the graph has no state '%s'", lua_tostring(state, value));
            }
            return;
        }
        const auto parameter = graph.findParameter(key);
        if (!parameter) {
            luaL_error(state, "the graph has no parameter '%s'", std::string(key).c_str());
        }
        const auto number = static_cast<float>(luaL_checknumber(state, value));
        if (!std::isfinite(number)) {
            luaL_error(state, "parameters are finite");
        }
        component.parameters.at(*parameter) = number;
    });
    if (next) { // After the parameters: they place the new state.
        enterState(component, graph, *next, 0.0F);
    }
    const std::size_t offset = host.writeBytes_.size();
    std::ranges::copy(std::as_bytes(std::span(&component, 1)),
                      std::back_inserter(host.writeBytes_));
    host.writes_.push_back(Write{.entity = entity, .component = kGraph, .offset = offset});
    return 0;
}

} // namespace kagami::runtime

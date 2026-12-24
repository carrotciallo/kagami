// SPDX-License-Identifier: Apache-2.0
// The action input of the tick for scripts (docs/input.md §3), by the slots of the ActionMap.
#include "script_host.hpp"

#include <lua.h>
#include <lualib.h>

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace kagami::runtime {
namespace {

[[nodiscard]] std::size_t slotArgument(lua_State* state, std::size_t count) {
    const double slot = luaL_checknumber(state, 1);
    if (slot < 0.0 || slot >= static_cast<double>(count) || std::floor(slot) != slot) { // NaN too.
        luaL_error(state, "slots are whole numbers from 0 to %d", static_cast<int>(count) - 1);
    }
    return static_cast<std::size_t>(slot);
}

int pushButton(lua_State* state, std::uint64_t buttons) {
    lua_pushboolean(state,
                    static_cast<int>((buttons >> slotArgument(state, kMaxButtonActions)) & 1U));
    return 1;
}

} // namespace

int ScriptHost::luaHeld(lua_State* state) {
    return pushButton(state, hostOf(state).world_->actions->held);
}

int ScriptHost::luaPressed(lua_State* state) {
    return pushButton(state, hostOf(state).world_->actions->pressed);
}

int ScriptHost::luaReleased(lua_State* state) {
    return pushButton(state, hostOf(state).world_->actions->released);
}

int ScriptHost::luaAxis(lua_State* state) {
    const std::size_t slot = slotArgument(state, kMaxAxisSlots);
    lua_pushnumber(state, static_cast<double>(hostOf(state).world_->actions->axes.at(slot)));
    return 1;
}

} // namespace kagami::runtime

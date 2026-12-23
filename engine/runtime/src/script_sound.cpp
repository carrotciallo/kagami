// SPDX-License-Identifier: Apache-2.0
// kagami.play_sound of the script table (docs/audio.md §6).
#include "script_host.hpp"
#include "validation.hpp"

#include <lua.h>
#include <lualib.h>

#include <cstddef>
#include <optional>
#include <string_view>

namespace kagami::runtime {
namespace {

/// Of one handler call.
constexpr std::size_t kMaxSounds = 16;

/// The options {gain, pitch, position, minDistance} at `index`.
void readOptions(lua_State* state, int index, SoundStart& sound) {
    if (!lua_istable(state, index)) {
        luaL_error(state, "sound options are a table");
    }
    lua_pushnil(state);
    while (lua_next(state, index) != 0) {
        std::size_t length = 0;
        const char* text =
            lua_type(state, -2) == LUA_TSTRING ? lua_tolstring(state, -2, &length) : "";
        const std::string_view key(text, length);
        const int value = lua_absindex(state, -1);
        if (key == "gain") {
            sound.gain = static_cast<float>(luaL_checknumber(state, value));
        } else if (key == "pitch") {
            sound.pitch = static_cast<float>(luaL_checknumber(state, value));
        } else if (key == "minDistance") {
            sound.minDistance = static_cast<float>(luaL_checknumber(state, value));
        } else if (key == "position") {
            sound.position = vectorArgument(state, value, "position");
        } else {
            luaL_error(state, "a sound has gain, pitch, position and minDistance");
        }
        lua_pop(state, 1);
    }
}

} // namespace

int ScriptHost::luaPlaySound(lua_State* state) {
    ScriptHost& host = hostOf(state);
    charge(state, 1);
    const std::optional<Guid> guid = parseGuid(luaL_checkstring(state, 1));
    if (!guid) {
        luaL_error(state, "a sound is named by its GUID");
    }
    SoundStart sound{.tick = host.tick_, .sound = *guid};
    if (!lua_isnoneornil(state, 2)) {
        readOptions(state, 2, sound);
    }
    const AudioSource limits{
        .gain = sound.gain, .pitch = sound.pitch, .minDistance = sound.minDistance};
    if (const auto valid = validateAudioSource(limits); !valid) {
        luaL_error(state, "%s", valid.error().message.c_str());
    }
    if (host.sounds_.size() == kMaxSounds) {
        luaL_error(state, "a handler starts at most %d sounds per call",
                   static_cast<int>(kMaxSounds));
    }
    host.sounds_.push_back(sound);
    return 0;
}

} // namespace kagami::runtime

// SPDX-License-Identifier: Apache-2.0
// kagami.play_sound, mix and music of the script table (docs/audio.md §6, docs/gameplay.md §8).
#include "script_host.hpp"
#include "validation.hpp"

#include <lua.h>
#include <lualib.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::runtime {
namespace {

/// Of one handler call.
constexpr std::size_t kMaxSounds = 16;

/// The bus that the string at `index` names.
[[nodiscard]] AudioBus busArgument(lua_State* state, int index) {
    const std::string_view name = luaL_checkstring(state, index);
    const auto values = reflection::kAudioBusEnum.values;
    const auto found = std::ranges::find(values, name, &reflect::EnumValue::name);
    if (found == values.end()) {
        luaL_error(state, "bus is Music, Ambience, Effects, Voice or Ui");
    }
    return static_cast<AudioBus>(found->value);
}

/// The options {gain, pitch, position, minDistance, bus} at `index`.
void readOptions(lua_State* state, int index, SoundStart& sound) {
    readMembers(state, index, "sound options are a table", [&](std::string_view key, int value) {
        if (key == "gain") {
            sound.gain = static_cast<float>(luaL_checknumber(state, value));
        } else if (key == "pitch") {
            sound.pitch = static_cast<float>(luaL_checknumber(state, value));
        } else if (key == "minDistance") {
            sound.minDistance = static_cast<float>(luaL_checknumber(state, value));
        } else if (key == "bus") {
            sound.bus = busArgument(state, value);
        } else if (key == "position") {
            sound.position = vectorArgument(state, value, "position");
        } else {
            luaL_error(state, "a sound has gain, pitch, position, minDistance and bus");
        }
    });
}

} // namespace

int ScriptHost::luaPlaySound(lua_State* state) {
    ScriptHost& host = hostOf(state);
    charge(state, 1);
    const std::optional<Guid> guid = parseGuid(luaL_checkstring(state, 1));
    if (!guid) {
        luaL_error(state, "a sound is named by its GUID");
    }
    SoundStart sound{.tick = host.world_->tick, .sound = *guid};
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

int ScriptHost::luaMix(lua_State* state) {
    using Gain = std::pair<std::string_view, float AudioMix::*>;
    static constexpr std::array<Gain, 6> kGains{{{"music", &AudioMix::music},
                                                 {"ambience", &AudioMix::ambience},
                                                 {"effects", &AudioMix::effects},
                                                 {"voice", &AudioMix::voice},
                                                 {"ui", &AudioMix::ui},
                                                 {"duck", &AudioMix::duck}}};
    const std::span<const Gain> gains(kGains);
    ScriptHost& host = hostOf(state);
    charge(state, 1);
    AudioMix mix = host.mix_.value_or(host.world_->registry->resource<AudioMix>());
    readMembers(state, 1, "mix takes a table", [&](std::string_view key, int value) {
        const auto field = std::ranges::find(gains, key, &Gain::first);
        if (field == gains.end()) {
            luaL_error(state, "a mix has music, ambience, effects, voice, ui and duck");
        }
        mix.*field->second = static_cast<float>(luaL_checknumber(state, value));
    });
    if (const auto valid = validateAudioMix(mix); !valid) {
        luaL_error(state, "%s", valid.error().message.c_str());
    }
    host.mix_ = mix;
    return 0;
}

int ScriptHost::luaMusic(lua_State* state) {
    ScriptHost& host = hostOf(state);
    charge(state, 1);
    if (lua_isnoneornil(state, 1)) {
        host.music_ = SetMusic{};
        return 0;
    }
    const std::optional<Guid> guid = parseGuid(luaL_checkstring(state, 1));
    if (!guid) {
        luaL_error(state, "music is named by its GUID");
    }
    std::size_t length = 0;
    const char* name = luaL_optlstring(state, 2, "", &length);
    if (!validMusicState({name, length})) {
        luaL_error(state, "a state has a name of at most 63 bytes");
    }
    host.music_ = SetMusic{.asset = *guid, .state = std::string(name, length)};
    return 0;
}

} // namespace kagami::runtime

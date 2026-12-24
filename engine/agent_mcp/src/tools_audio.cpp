// SPDX-License-Identifier: Apache-2.0
// The sounds being heard (docs/audio.md §6).
#include "tools.hpp"

#include <kagami/runtime/audio_player.hpp>

#include <cstddef>
#include <string_view>

namespace kagami::agent_mcp {
namespace {

[[nodiscard]] std::string_view nameOf(runtime::AudioBus bus) {
    return runtime::reflection::kAudioBusEnum.values[static_cast<std::size_t>(bus)].name;
}

} // namespace

ToolOutput Session::audioVoices() const {
    if (targets_.audio == nullptr) {
        return toolError("this host plays no sound");
    }
    const runtime::World& world = *targets_.world;
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_val* voices = yyjson_mut_arr(d);
    for (const runtime::AudibleSound& sound : targets_.audio->audible()) {
        yyjson_mut_val* item = yyjson_mut_arr_add_obj(d, voices);
        if (sound.source.isValid()) {
            yyjson_mut_obj_add_uint(d, item, "id", sound.source.packed());
            const std::string_view name = runtime::nameOf(world.registry(), sound.source);
            yyjson_mut_obj_add_strncpy(d, item, "name", name.data(), name.size());
            yyjson_mut_obj_add_real(d, item, "time", sound.time);
        }
        if (const auto* entry = targets_.assets->manifest().find(sound.sound); entry != nullptr) {
            const std::string_view name = runtime::Manifest::nameOf(*entry);
            yyjson_mut_obj_add_strncpy(d, item, "sound", name.data(), name.size());
        }
        const std::string_view bus = nameOf(sound.bus);
        yyjson_mut_obj_add_strncpy(d, item, "bus", bus.data(), bus.size());
        yyjson_mut_obj_add_real(d, item, "loudness", static_cast<double>(sound.loudness));
        yyjson_mut_obj_add_real(d, item, "gain", static_cast<double>(sound.params.gain));
        yyjson_mut_obj_add_real(d, item, "pitch", static_cast<double>(sound.params.pitch));
        yyjson_mut_obj_add_bool(d, item, "spatial", sound.spatial);
        if (sound.spatial) {
            yyjson_mut_obj_add_val(d, item, "offset", json::vec3(d, sound.params.position));
            const auto& [low, middle, high] = sound.params.bandGains;
            yyjson_mut_obj_add_val(d, item, "bandGains", json::vec3(d, Vec3{low, middle, high}));
            yyjson_mut_obj_add_real(d, item, "reverbSend",
                                    static_cast<double>(sound.params.reverbSend));
        }
    }
    yyjson_mut_obj_add_uint(d, root, "tick", world.tickIndex());
    yyjson_mut_obj_add_val(d, root, "voices", voices);
    return toolResult(d, root);
}

} // namespace kagami::agent_mcp
